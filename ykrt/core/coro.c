#include "core/coro_internal.h"

#include <stdlib.h>
#include <string.h>
#include <windows.h>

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
    if (!desc || !desc->state || !valid_value(desc->return_value) || !valid_alignment(desc->payload_align) || (desc->slot_count && !desc->slots) || (desc->dependency_count && !desc->dependencies) || (desc->read_count && !desc->reads))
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
    if (ykrt_coro_in_update(space) || (space->scheduler && space->scheduler->closing))
        return YK_ERR_DENIED;
    if (require_idle && (space->enter_depth || space->unwind_top || (space->scheduler && (space->scheduler->running || space->scheduler->driving))))
        return YK_ERR_DENIED;
    return YK_OK;
}

YkCoroScheduler* ykrt_coro_scheduler(YkSpace* space) {
    if (!space->scheduler)
        space->scheduler = (YkCoroScheduler*)calloc(1, sizeof(YkCoroScheduler));
    return space->scheduler;
}

static YkTask* current_task(YkSpace* space) {
    if (!ykrt_space_thread_owns(space))
        yk_panic(NULL, "suspension on the wrong thread");
    YkTask* task = space->scheduler ? space->scheduler->running : NULL;
    if (!task)
        yk_panic(space, "suspension requires a running task");
    return task;
}

YkCoroSignal ykrt_coro_signal(const YkSpace* space) {
    const YkTask* task = space->scheduler ? space->scheduler->running : NULL;
    return task ? task->signal : YK_CORO_RETURNED;
}

const YkCoroFrame* ykrt_coro_trace(const YkSpace* space) {
    const YkCoroScheduler* scheduler = space->scheduler;
    const YkTask* task = scheduler ? scheduler->running : NULL;
    if (!task || !task->top)
        return NULL;
    /* 恢复中的顶帧已在活动调用链上。异步转换及其宿主重入发生在恢复之前，保留完整等待链 */
    return scheduler->resuming && space->top_frame ? task->top->parent : task->top;
}

/* 调用凭证只在原生回调的动态范围内有效。挂起信号在其返回之后才对脚本可见 */
struct YkSuspendCall {
    YkTask* task;
    YkNativeBinding* binding;
    uint32_t enter_depth;
    int requested;
    uint64_t delay;
};

static YkStatus check_request(YkSuspendCall* call) {
    if (!call)
        return YK_ERR_INVALID_ARG;
    YkSpace* space = call->binding->space;
    if (!ykrt_space_thread_owns(space) || space->enter_depth != call->enter_depth || call->requested || space->in_host_cleanup || space->in_finalizer)
        return YK_ERR_DENIED;
    return YK_OK;
}

YkStatus yk_suspend_delay(YkSuspendCall* call, uint64_t milliseconds) {
    YkStatus status = check_request(call);
    if (status != YK_OK)
        return status;
    if (strcmp(call->binding->suspend_result, "Unit") != 0)
        return YK_ERR_INVALID_ARG;
    call->requested = 1;
    call->delay = milliseconds;
    return YK_OK;
}

YkStatus yk_suspend_yield(YkSuspendCall* call) {
    return yk_suspend_delay(call, 0);
}

YkStatus yk_suspend_await(YkSuspendCall* call, uint64_t token_id, YkAsyncConvertFn convert) {
    YkStatus status = check_request(call);
    if (status != YK_OK)
        return status;
    if (!convert && strcmp(call->binding->suspend_result, "Unit") != 0)
        return YK_ERR_INVALID_ARG;
    YkCoroTicket* ticket = ykrt_coro_claim(call->task, token_id);
    if (!ticket)
        return YK_ERR_NOT_FOUND;
    /* 续体分配失败或回调中止时，退出路径也能找到并归还凭据 */
    call->task->wait = ticket;
    ticket->convert = convert;
    ticket->binding = call->binding;
    ++ticket->binding->refs;
    call->requested = 1;
    return YK_OK;
}

YkTask* ykrt_coro_suspend_context(YkSpace* space) {
    YkTask* task = current_task(space);
    if (task->signal != YK_CORO_RETURNED || task->wait || space->native_depth)
        yk_panic(space, "invalid suspension during cleanup or host re-entry");
    return task;
}

void ykrt_coro_suspend(YkSpace* space, YkTask* task, uint64_t delay) {
    if (task->cancel_requested) {
        if (task->wait)
            ykrt_coro_consume(space, task->wait);
        /* 有子任务时先保存当前清理链，最后一个子任务退出才允许父级恢复清理 */
        task->signal = ykrt_coro_draining(task) ? YK_CORO_SUSPENDED : YK_CORO_CANCELLING;
        return;
    }
    if (delay && !ykrt_coro_add_timer(space, task, delay))
        yk_panic(space, "out of memory scheduling timer");
    task->signal = YK_CORO_SUSPENDED;
}

void ykrt_coro_native(YkSpace* space, YkNativeBinding* binding, void* args, void* ret, const YkTypeDesc* gc_type) {
    YkTask* task = ykrt_coro_suspend_context(space);
    YkSuspendCall call = {.task = task, .binding = binding, .enter_depth = space->enter_depth};
    /* 完成后到宿主回调退出之间也可能触发 GC。只在回调的动态范围内借用输出地址 */
    task->scheduler->native_result = (YkTypedRoot){ret, gc_type};
    ++space->native_depth;
    YkStatus status = binding->suspend_fn(space, binding->user_data, &call, args, ret);
    --space->native_depth;
    task->scheduler->native_result = (YkTypedRoot){0};
    if (status != YK_OK)
        yk_panic(space, "suspending native callback failed");
    if (call.requested)
        ykrt_coro_suspend(space, task, call.delay);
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
    YkTask* task = current_task(space);
    /* 无须等子任务的同步取消直接走清理边 */
    if (task->signal == YK_CORO_RETURNED || task->signal == YK_CORO_CANCELLING)
        return task->signal;
    if (task->signal != YK_CORO_SUSPENDED || !ykrt_coro_valid_frame(desc))
        yk_panic(space, "invalid coroutine checkpoint");
    if (task->tail)
        check_return_slot(space, task->tail, desc->result);
    if (!task->pending && task->wait) {
        /* 允许先绑定后装载。首次实际等待时已确定空间内的类型表示，后续只核对布局 */
        YkNativeBinding* binding = task->wait->binding;
        if (!binding->suspend_align) {
            const char* sig = binding->suspend_result;
            YkSigAbiLayout layout;
            if (!ykrt_resolve_sig_abi_layout(space, NULL, 0, NULL, sig, strlen(sig), 0, &layout))
                yk_panic(space, "unresolved completion result layout");
            binding->suspend_size = layout.size;
            binding->suspend_align = layout.align;
        }
        if (desc->result.size != binding->suspend_size || desc->result.align != binding->suspend_align)
            yk_panic(space, "invalid completion result layout");
    }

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

YkCoroSignal ykrt_coro_aot_checkpoint(YkSpace* space, uint32_t inst_id, const YkCoroFrameDesc* desc, void** payload) {
    return checkpoint(space, NULL, inst_id, desc, payload);
}

static void* return_slot(YkCoroFrame* frame) {
    return frame->desc->result.size ? (uint8_t*)ykrt_coro_payload(frame) + frame->desc->result_offset : NULL;
}

static void scan_frame(YkCoroFrame* frame, YkRootVisitFn visit, YkRootVisitFn visit_result, void* ctx) {
    const YkCoroFrameDesc* desc = frame->desc;
    for (uint32_t i = 0; i < desc->slot_count; ++i) {
        const YkCoroSlot* slot = &desc->slots[i];
        if (slot->value.gc_type)
            ykrt_gc_scan_value((uint8_t*)ykrt_coro_payload(frame) + slot->offset, slot->value.gc_type, visit, ctx);
    }
    if (desc->result.gc_type)
        ykrt_gc_scan_value(return_slot(frame), desc->result.gc_type, visit_result, ctx);
}

void ykrt_coro_scan_frame(YkCoroFrame* frame, YkRootVisitFn visit, void* ctx) {
    scan_frame(frame, visit, visit, ctx);
}

static void scan_chain(YkCoroFrame* frame, YkRootVisitFn visit, YkRootVisitFn visit_top, YkVersionVisitFn version, void* ctx) {
    for (; frame; frame = frame->parent) {
        visit(ctx, frame);
        version(ctx, frame->vm_version, frame->inst_id);
        scan_frame(frame, visit, visit_top, ctx);
        visit_top = visit;
    }
}

void ykrt_coro_scan_roots(YkSpace* space, YkRootVisitFn visit, YkRootVisitFn visit_native, YkVersionVisitFn version, void* ctx) {
    if (!space->scheduler)
        return;
    const YkTypedRoot* root = &space->scheduler->native_result;
    if (root->desc)
        ykrt_gc_scan_value(root->ptr, root->desc, visit_native, ctx);
    for (YkTask* task = space->scheduler->tasks; task; task = task->next) {
        if (task->scope)
            visit(ctx, task->scope);
        if (task->tree && task->tree->job) {
            visit(ctx, task->tree->job);
            if (task->tree->entry)
                visit(ctx, task->tree->entry);
        }
        /* 旧链和正在建立的新链都必须可达。异步结果转换期间，顶帧的返回槽仍由宿主填写 */
        scan_chain(task->top, visit, task->wait && task->state == YK_TASK_RUNNING ? visit_native : visit, version, ctx);
        scan_chain(task->pending, visit, visit, version, ctx);
        if (task->result_ref && (task->state == YK_TASK_RUNNING || task->state == YK_TASK_DONE))
            ykrt_gc_scan_value(task->result, &g_yk_anyref_slot_type_desc, visit, ctx);
    }
}

static void remove_ready(YkTask* task) {
    YkCoroScheduler* scheduler = task->scheduler;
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

void ykrt_coro_ready(YkTask* task) {
    YkCoroScheduler* scheduler = task->scheduler;
    ykrt_coro_remove_timer(task);
    task->state = task->cancel_requested ? YK_TASK_CANCEL_PENDING : YK_TASK_READY;
    if (ykrt_coro_draining(task)) {
        remove_ready(task);
        return;
    }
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

static int finished(const YkTask* task) {
    return task->state == YK_TASK_DONE || task->state == YK_TASK_CANCELLED || task->state == YK_TASK_PANICKED;
}

static void drop_task(YkCoroScheduler* scheduler, YkTask* task) {
    if (task->prev)
        task->prev->next = task->next;
    else
        scheduler->tasks = task->next;
    if (task->next)
        task->next->prev = task->prev;
    if (task->value_root)
        yk_value_root_destroy(task->value_root);
    /* 只有失败根任务保留单独分配的诊断，子任务的内嵌节点已在发布前脱链 */
    if (task->tree)
        free(task->tree);
    free(task);
}

void ykrt_coro_publish(YkTask* task, YkTaskState state) {
    YkCoroScheduler* scheduler = task->scheduler;
    if (state != YK_TASK_DONE && task->value_root) {
        yk_value_root_destroy(task->value_root);
        task->value_root = NULL;
        task->result = NULL;
    }
    task->state = state;
    --scheduler->stats.active;
    if (task->detached && task != scheduler->driving && !scheduler->closing)
        drop_task(scheduler, task);
}

typedef struct YkCoroRun {
    YkTask* task;
    const YkTaskTarget* start;
} YkCoroRun;

/* 每次恢复从新的宿主保护边界进入。父级只由这个循环接管，永不从子级递归调用 */
static YkStatus run_chain(YkSpace* space, void* data) {
    YkCoroRun* run = (YkCoroRun*)data;
    YkTask* task = run->task;
    const YkVmHooks* hooks = ykrt_vm_hooks();
    if (!task->top && task->cancel_requested) {
        task->signal = YK_CORO_CANCELLING;
        return YK_OK;
    }
    if (task->wait) {
        if (!task->cancel_requested)
            ykrt_coro_convert(space, task->wait, return_slot(task->top));
        ykrt_coro_consume(space, task->wait);
    }
    do {
        YkCoroFrame* frame = task->top;
        /* 转换回调或刚返回的内帧也可请求取消。保留尚未接管的外帧，等后代清理再恢复 */
        if (frame && ykrt_coro_draining(task)) {
            task->signal = YK_CORO_SUSPENDED;
            return YK_OK;
        }
        YkCoroFrame* parent = frame ? frame->parent : NULL;
        void* ret = parent ? return_slot(parent) : task->result;
        task->signal = frame && task->cancel_requested ? YK_CORO_CANCELLING : YK_CORO_RETURNED;
        YkStatus status = YK_OK;
        if (!frame) {
            /* 排队的子任务和宿主交入的闭包使用同一入口 */
            const YkTaskTarget child = {.closure = task->tree ? task->tree->entry : NULL};
            const YkTaskTarget* target = run->start ? run->start : &child;
            if (target->closure) {
                YkClosure* closure = target->closure;
                ykrt_closure_check_eligible(space, closure);
                closure->entry(space, closure->env, closure->vm_ctx, target->args, ret);
            } else if (target->main) {
                status = target->main->invoke(space, target->main->module, ret);
            } else {
                status = ykrt_invoke_export(space, target->aot_desc != NULL, target->aot_desc, target->module_name, target->symbol_key, target->args, ret);
            }
        } else {
            const YkCoroFrameDesc* desc = frame->desc;
            task->scheduler->resuming = 1;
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
            if (parent)
                check_return_slot(space, task->tail, parent->desc->result);
            else if (task->tail->desc->return_value.size != task->result_size || task->tail->desc->return_value.align != task->result_align)
                yk_panic(space, "incompatible task result layout");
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

static YkStatus drive(YkSpace* space, YkTask* task, const YkTaskTarget* start) {
    YkCoroScheduler* scheduler = task->scheduler;
    remove_ready(task);
    scheduler->running = task;
    task->state = YK_TASK_RUNNING;
    YkCoroRun run = {task, start};
    YkStatus status = ykrt_space_run_protected(space, run_chain, &run);
    scheduler->resuming = 0;
    if (task->tree)
        task->tree->entry = NULL;
    if (status == YK_OK && task->signal == YK_CORO_SUSPENDED) {
        if (!task->cancel_requested && ((task->wait && !task->wait->delivered) || task->timer_index || ykrt_coro_blocked(task)))
            task->state = YK_TASK_WAITING;
        else
            ykrt_coro_ready(task);
        scheduler->running = NULL;
        return YK_OK;
    }
    if (status != YK_OK) {
        scheduler->native_result = (YkTypedRoot){0};
        task->signal = YK_CORO_PANIC;
        ykrt_coro_remove_timer(task);
        if (task->wait)
            ykrt_coro_consume(space, task->wait);
    }
    task->top = NULL;
    task->pending = NULL;
    task->tail = NULL;
    scheduler->running = NULL;
    return ykrt_coro_complete(space, task, status);
}

/* 释放最后一个隐式持有理由之后，其他线程即可接管，当前入口不再访问空间或任务 */
YkStatus ykrt_coro_finish(YkSpace* space, YkStatus status) {
    if (!space->scheduler || !space->scheduler->stats.active)
        ykrt_space_bind_tasks(space, 0);
    return status;
}

YkStatus ykrt_coro_begin(YkSpace* space, YkTask** out_task) {
    if (!space)
        return YK_ERR_INVALID_ARG;
    if (out_task)
        *out_task = NULL;
    if (!ykrt_space_bind_tasks(space, 1))
        return YK_ERR_DENIED;
    YkStatus status = ykrt_coro_gate(space, 1);
    if (status == YK_OK && !out_task)
        status = YK_ERR_INVALID_ARG;
    return status == YK_OK ? YK_OK : ykrt_coro_finish(space, status);
}

void ykrt_coro_link(YkCoroScheduler* scheduler, YkTask* task) {
    task->scheduler = scheduler;
    task->next = scheduler->tasks;
    if (scheduler->tasks)
        scheduler->tasks->prev = task;
    scheduler->tasks = task;
    ++scheduler->stats.active;
}

YkStatus ykrt_coro_launch(YkSpace* space, const YkTaskTarget* target, YkTask** out_task) {
    YkCoroScheduler* scheduler = ykrt_coro_scheduler(space);
    if (!scheduler)
        return YK_ERR_OOM;
    YkSigAbiLayout result = target->layout;
    if (!valid_alignment(result.align))
        return YK_ERR_BAD_MODULE;
    size_t extra = target->aggregate ? 0 : (size_t)result.size + result.align - 1;
    YkTask* task = (YkTask*)calloc(1, sizeof(*task) + extra);
    if (!task)
        return YK_ERR_OOM;
    task->result_size = result.size;
    task->result_align = result.align;
    task->result_ref = result.is_ref;
    if (target->aggregate) {
        YkStatus status = ykrt_value_root_new(space, target->return_type, NULL, &task->value_root);
        if (status != YK_OK) {
            free(task);
            return status;
        }
        task->result = task->value_root->data;
    } else if (result.size) {
        task->result = (void*)align_up((uintptr_t)(task + 1), result.align);
    }
    ykrt_coro_link(scheduler, task);
    *out_task = task;
    return drive(space, task, target);
}

static YkStatus check_task(YkSpace* space, const YkTask* task, int require_idle) {
    YkStatus status = ykrt_coro_gate(space, require_idle);
    if (status != YK_OK)
        return status;
    if (!task || !space->scheduler || task->scheduler != space->scheduler || task->detached)
        return YK_ERR_INVALID_ARG;
    return YK_OK;
}

YkStatus yk_task_step(YkSpace* space, YkTask* task) {
    YkStatus status = check_task(space, task, 1);
    if (status != YK_OK)
        return status;
    if (finished(task))
        return YK_ERR_DENIED;
    ykrt_coro_poll(space);
    if (!task->queued)
        return YK_ERR_NOT_FOUND;
    return ykrt_coro_finish(space, drive(space, task, NULL));
}

YkStatus yk_space_pump(YkSpace* space, uint32_t budget, uint32_t* out_steps) {
    YkStatus status = ykrt_coro_gate(space, 1);
    if (status != YK_OK)
        return status;
    if (!out_steps)
        return YK_ERR_INVALID_ARG;
    *out_steps = 0;
    YkCoroScheduler* scheduler = space->scheduler;
    if (!scheduler)
        return YK_OK;
    ykrt_coro_poll(space);
    while (*out_steps < budget && scheduler->ready_head) {
        ++*out_steps;
        status = drive(space, scheduler->ready_head, NULL);
        if (status != YK_OK || !scheduler->stats.active)
            break;
    }
    return ykrt_coro_finish(space, status);
}

/* 每轮先签收完成并核对定时器。完成事件由队列在锁内创建和复位，不会丢失轮询到等待之间的投递 */
static YkStatus run_until(YkSpace* space, YkTask* task) {
    YkCoroScheduler* scheduler = task->scheduler;
    while (!finished(task)) {
        uint32_t timeout = ykrt_coro_poll(space);
        if (scheduler->ready_head) {
            YkStatus status = drive(space, scheduler->ready_head, NULL);
            if (finished(task))
                return status;
            continue;
        }
        if (timeout != UINT32_MAX && scheduler->clock) {
            ykrt_space_set_error(space, "custom clock requires host event loop");
            return YK_ERR_DENIED;
        }
        void* event;
        YkStatus status = yk_space_completion_event(space, &event);
        if (status != YK_OK)
            return status;
        if (WaitForSingleObject(event, timeout) == WAIT_FAILED) {
            ykrt_space_set_error(space, "waiting for task completion failed");
            return YK_ERR_DENIED;
        }
    }
    return task->state == YK_TASK_PANICKED ? ykrt_coro_failure(space, task) : YK_OK;
}

YkStatus yk_task_run(YkSpace* space, YkTask* task) {
    YkStatus status = check_task(space, task, 1);
    if (status != YK_OK)
        return status;
    YkCoroScheduler* scheduler = task->scheduler;
    /* 回调允许释放外部句柄，本次驱动仍须读到终态 */
    scheduler->driving = task;
    status = run_until(space, task);
    scheduler->driving = NULL;
    if (task->detached && finished(task))
        drop_task(scheduler, task);
    return ykrt_coro_finish(space, status);
}

YkStatus ykrt_coro_call_main(YkSpace* space, YkMainEntry* entry) {
    YkTask* task;
    YkStatus status = ykrt_coro_begin(space, &task);
    if (status != YK_OK)
        return status;
    YkTaskTarget target = {.main = entry, .layout = {.size = entry->returns_int ? sizeof(int32_t) : 0, .align = entry->returns_int ? _Alignof(int32_t) : 1}};
    status = ykrt_coro_launch(space, &target, &task);
    if (status == YK_OK)
        status = run_until(space, task);
    if (task) {
        if (!finished(task)) {
            /* 默认入口没有外部句柄，等待设施出错也须先排空本树 */
            ykrt_coro_cancel(task);
            YkStatus cleanup = run_until(space, task);
            if (cleanup != YK_OK)
                status = cleanup;
        } else if (task->state == YK_TASK_CANCELLED) {
            entry->exit_code = 1;
        } else if (status == YK_OK && entry->returns_int) {
            memcpy(&entry->exit_code, task->result, sizeof(entry->exit_code));
        }
        yk_task_release(space, task);
    }
    return ykrt_coro_finish(space, status);
}

YkStatus yk_task_cancel(YkSpace* space, YkTask* task) {
    YkStatus status = check_task(space, task, 0);
    if (status != YK_OK)
        return status;
    if (finished(task))
        return YK_ERR_DENIED;
    ykrt_coro_cancel(task);
    return YK_OK;
}

YkStatus yk_task_state(YkSpace* space, const YkTask* task, YkTaskState* out) {
    YkStatus status = check_task(space, task, 0);
    if (status != YK_OK)
        return status;
    if (!out)
        return YK_ERR_INVALID_ARG;
    *out = task->state;
    return YK_OK;
}

YkStatus yk_task_result(YkSpace* space, const YkTask* task, void* out, size_t size) {
    YkStatus status = check_task(space, task, 0);
    if (status != YK_OK)
        return status;
    if (task->state != YK_TASK_DONE)
        return task->state == YK_TASK_PANICKED ? ykrt_coro_failure(space, task) : YK_ERR_DENIED;
    if ((size && !out) || task->result_size != size)
        return YK_ERR_INVALID_ARG;
    if (size)
        memcpy(out, task->result, size);
    return YK_OK;
}

YkStatus yk_task_release(YkSpace* space, YkTask* task) {
    /* 宿主清理可析构持有的任务，包括关闭空间时尚待遍历的其他任务 */
    YkStatus status = ykrt_space_check_release_access(space);
    if (status != YK_OK)
        return status;
    if (!task || !space->scheduler || task->scheduler != space->scheduler || task->detached)
        return YK_ERR_INVALID_ARG;
    if (finished(task) && task != space->scheduler->driving && !space->scheduler->closing)
        drop_task(space->scheduler, task);
    else
        task->detached = 1;
    return YK_OK;
}

YkStatus yk_space_task_stats(YkSpace* space, YkTaskStats* out) {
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
    if (scheduler->running || scheduler->driving || scheduler->closing)
        return YK_ERR_DENIED;
    scheduler->closing = 1;
    YkStatus failure = YK_OK;
    for (YkTask* task = scheduler->tasks; task; task = task->next) {
        if (!finished(task))
            ykrt_coro_cancel(task);
    }
    while (scheduler->ready_head) {
        YkStatus status = drive(space, scheduler->ready_head, NULL);
        if (failure == YK_OK)
            failure = status;
    }
    /* 失败时按 yk_space_destroy 约定保留所有权，已完成或已中止的清理不会在重试时重放 */
    if (failure != YK_OK) {
        for (YkTask *task = scheduler->tasks, *next; task; task = next) {
            next = task->next;
            if (task->detached)
                drop_task(scheduler, task);
        }
        scheduler->closing = 0;
        return ykrt_coro_finish(space, failure);
    }
    ykrt_coro_close_hub(space);
    return YK_OK;
}

/* 挂起链与生产端已处理完毕。所有宿主清理结束后才能使最后的任务句柄失效 */
void ykrt_coro_destroy_space(YkSpace* space) {
    YkCoroScheduler* scheduler = space->scheduler;
    if (!scheduler)
        return;
    while (scheduler->tasks)
        drop_task(scheduler, scheduler->tasks);
    space->scheduler = NULL;
    free(scheduler->timers);
    free(scheduler);
}
