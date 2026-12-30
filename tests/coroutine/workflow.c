#include "workflow.h"
#include "steps.h"
#include "yaniko/bind.h"

#include <stdio.h>
#include <windows.h>

#define CHECK(expr)                                                                                                                                                                                                                            \
    do {                                                                                                                                                                                                                                       \
        if (!(expr)) {                                                                                                                                                                                                                         \
            fprintf(stderr, "[coroutine] %s:%d %s failed (%s)\n", __FILE__, __LINE__, #expr, yk_space_last_error(space));                                                                                                                      \
            goto cleanup;                                                                                                                                                                                                                      \
        }                                                                                                                                                                                                                                      \
    } while (0)

typedef struct YkTestDelivery {
    int64_t value;
    YkAsyncToken* token;
    DWORD producer;
    DWORD released_by;
    int releases;
    YkStatus post;
} YkTestDelivery;

static void dispose_result(void* data) {
    YkTestDelivery* delivery = (YkTestDelivery*)data;
    ++delivery->releases;
    delivery->released_by = GetCurrentThreadId();
}

static DWORD WINAPI deliver(LPVOID ctx) {
    YkTestDelivery* delivery = (YkTestDelivery*)ctx;
    delivery->producer = GetCurrentThreadId();
    delivery->value = 42;
    delivery->post = yk_async_post(delivery->token, delivery, dispose_result);
    return 0;
}

static int32_t read_int(YkSpace* space, const char* module, const char* name) {
    const YkHostFuncSig sig = {0u, 0u, NULL, "Int"};
    int32_t value = 0;
    return yk_space_call(space, module, name, &sig, NULL, &value) == YK_OK ? value : INT32_MIN;
}

static int run_once(int ui_vm, int io_vm, int cancel, int structured) {
    int failed = 1;
    YkTask* task = NULL;
    YkFuncHandle* handle = NULL;
    YkTestDelivery delivery = {0};
    YkSpace* space = yk_space_create();
    CHECK(space);
    CHECK(yk_space_register_std_natives(space) == YK_OK);
    CHECK(bind_test_steps(space) == YK_OK);
    CHECK(yk_space_load_module_file(space, io_vm ? YK_STD_YKB_PATH : YK_STD_YKN_PATH, NULL, 0u) == YK_OK);
    CHECK(yk_space_load_module_file(space, io_vm ? YK_CORO_DIR "/coro_io.ykb" : YK_CORO_DIR "/coro_io.ykn", NULL, 0u) == YK_OK);
    CHECK(yk_space_load_module_file(space, ui_vm ? YK_CORO_DIR "/coro_ui.ykb" : YK_CORO_DIR "/coro_ui.ykn", NULL, 0u) == YK_OK);

    YkTaskStats stats;
    YkTaskState state;
    int32_t zero = 0, result = -1;
    CHECK(YK_START_TASK(space, "coro_ui", "instant", YK_SIG_INT, zero, &task, YK_SIG_INT) == YK_OK);
    CHECK(yk_task_result(space, task, &result, sizeof(result)) == YK_OK && result == 0);
    CHECK(yk_space_task_stats(space, &stats) == YK_OK && stats.frames_allocated == 0 && stats.active == 0);
    CHECK(yk_task_release(space, task) == YK_OK);
    task = NULL;

    DWORD owner = GetCurrentThreadId();
    CHECK(yk_async_create(space, NULL, NULL, &delivery.token) == YK_OK);
    uint64_t ticket = yk_async_id(delivery.token);

    /* 线程 B 第一次入口已经完全返回，等待期间可独立运行其他脚本与 GC */
    void* event = NULL;
    CHECK(yk_space_completion_event(space, &event) == YK_OK && WaitForSingleObject(event, 0) == WAIT_TIMEOUT);
    CHECK(yk_space_resolve_suspend(space, "coro_ui", structured ? "displayStructured" : "displayResult", YK_FUNC_SIG(YK_SIG_INT, YK_SIG_ULONG), &handle) == YK_OK);
    CHECK(yk_func_handle_start(space, handle, &ticket, sizeof(ticket), &task) == YK_OK);
    CHECK(yk_func_handle_release(space, handle) == YK_OK);
    handle = NULL;
    CHECK(yk_task_state(space, task, &state) == YK_OK && state == YK_TASK_WAITING);
    uint32_t steps;
    CHECK(yk_space_task_stats(space, &stats) == YK_OK && stats.active == (structured ? 4u : 1u));
    if (structured) {
        CHECK(read_int(space, "coro_io", "events") == 0 && yk_gc_collect(space) == YK_OK);
        CHECK(yk_space_pump(space, 16, &steps) == YK_OK && steps == 4);
    } else {
        CHECK(stats.frames_allocated == 2);
    }
    CHECK(yk_task_step(space, task) == YK_ERR_NOT_FOUND);
    CHECK(read_int(space, "coro_io", "events") == 12 && read_int(space, "coro_ui", "shown") == -1);
    CHECK(yk_gc_collect(space) == YK_OK);

    /* 工作线程只借用独立数据。即使通知超时，也要在检查结果或离开当前栈帧前等它退出 */
    HANDLE worker = CreateThread(NULL, 0, deliver, &delivery, 0, NULL);
    CHECK(worker);
    DWORD notified = WaitForSingleObject(event, 10000);
    DWORD joined = WaitForSingleObject(worker, INFINITE);
    BOOL closed = CloseHandle(worker);
    CHECK(joined == WAIT_OBJECT_0 && closed && notified == WAIT_OBJECT_0);
    CHECK(delivery.producer != owner && delivery.post == YK_OK && delivery.releases == 0);
    CHECK(yk_task_state(space, task, &state) == YK_OK && state == YK_TASK_WAITING);
    CHECK(read_int(space, "coro_io", "events") == 12 && read_int(space, "coro_ui", "shown") == -1);
    CHECK(yk_async_post(delivery.token, NULL, NULL) == YK_ERR_DENIED);

    CHECK(yk_space_pump(space, 0, &steps) == YK_OK && steps == 0);
    CHECK(WaitForSingleObject(event, 0) == WAIT_TIMEOUT);
    CHECK(yk_task_state(space, task, &state) == YK_OK && state == (structured ? YK_TASK_WAITING : YK_TASK_READY));
    if (cancel)
        CHECK(yk_task_cancel(space, task) == YK_OK);
    CHECK(yk_gc_collect(space) == YK_OK);
    CHECK(yk_space_pump(space, 16, &steps) == YK_OK && (structured ? steps >= 4 : steps == 1));
    CHECK(delivery.releases == 1 && delivery.released_by == owner);
    CHECK(yk_task_state(space, task, &state) == YK_OK && state == (cancel ? YK_TASK_CANCELLED : YK_TASK_DONE));
    CHECK(yk_space_task_stats(space, &stats) == YK_OK && (structured ? stats.resumes > 2 : stats.resumes == 2) && !stats.active && !stats.tickets);
    CHECK(read_int(space, "coro_io", "events") == (cancel ? 124568 : 12345678));
    CHECK(read_int(space, "coro_ui", "shown") == (cancel ? -1 : 42));
    CHECK(yk_task_result(space, task, &result, sizeof(result)) == (cancel ? YK_ERR_DENIED : YK_OK));
    CHECK(result == (cancel ? 0 : 42));
    CHECK(yk_task_release(space, task) == YK_OK);
    task = NULL;
    CHECK(yk_gc_collect(space) == YK_OK);
    failed = 0;

cleanup:
    /* 首次执行即 panic 也可能已有句柄。关闭会取消余下任务并归还尚未消费的投递 */
    if (handle && yk_func_handle_release(space, handle) != YK_OK)
        failed = 1;
    if (task && yk_task_release(space, task) != YK_OK)
        failed = 1;
    if (space) {
        YkStatus status = yk_space_destroy(space);
        if (status != YK_OK) {
            fprintf(stderr, "[coroutine] space destroy failed (%s)\n", yk_space_last_error(space));
            failed = 1;
            if (status == YK_ERR_PANIC)
                status = yk_space_destroy(space);
        }
        if (status == YK_OK && delivery.token && yk_async_post(delivery.token, NULL, NULL) != YK_ERR_DENIED)
            failed = 1;
    }
    if (delivery.token)
        yk_async_release(delivery.token);
    return failed;
}

int run_coroutine_workflow(int ui_vm, int io_vm) {
    fprintf(stderr, "[coroutine] UI %s -> fetch %s\n", ui_vm ? "VM" : "AOT", io_vm ? "VM" : "AOT");
    return run_once(ui_vm, io_vm, 0, 0) || run_once(ui_vm, io_vm, 1, 0) || run_once(ui_vm, io_vm, 0, 1) || run_once(ui_vm, io_vm, 1, 1);
}
