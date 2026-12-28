#include "workflow.h"
#include "core/coro.h"

#include <stdio.h>
#include <windows.h>

#define CHECK(expr)                                                                                                                                                                                                                            \
    do {                                                                                                                                                                                                                                       \
        if (!(expr)) {                                                                                                                                                                                                                         \
            fprintf(stderr, "[coroutine] %s:%d %s failed (%s)\n", __FILE__, __LINE__, #expr, yk_space_last_error(space));                                                                                                                      \
            return 1;                                                                                                                                                                                                                          \
        }                                                                                                                                                                                                                                      \
    } while (0)

typedef struct YkTestDelivery {
    YkAsyncToken* token;
    HANDLE ready;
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
    if (WaitForSingleObject(delivery->ready, 10000) != WAIT_OBJECT_0)
        return 1;
    delivery->post = ykrt_coro_post(delivery->token, 42, dispose_result, delivery);
    return 0;
}

static int32_t read_int(YkSpace* space, const char* module, const char* name) {
    const YkHostFuncSig sig = {0u, 0u, NULL, "Int"};
    int32_t value = 0;
    return yk_space_call(space, module, name, &sig, NULL, &value) == YK_OK ? value : INT32_MIN;
}

static int run_once(int ui_vm, int io_vm, int cancel) {
    YkSpace* space = yk_space_create();
    CHECK(space);
    CHECK(yk_space_register_std_natives(space) == YK_OK);
    CHECK(yk_space_load_module_file(space, io_vm ? YK_STD_YKB_PATH : YK_STD_YKN_PATH, NULL, 0u) == YK_OK);
    CHECK(yk_space_load_module_file(space, io_vm ? YK_CORO_DIR "/coro_io.ykb" : YK_CORO_DIR "/coro_io.ykn", NULL, 0u) == YK_OK);
    CHECK(yk_space_load_module_file(space, ui_vm ? YK_CORO_DIR "/coro_ui.ykb" : YK_CORO_DIR "/coro_ui.ykn", NULL, 0u) == YK_OK);

    YkCoroTask* task = NULL;
    YkCoroStats stats;
    YkTaskState state;
    int32_t zero = 0, result = -1;
    CHECK(ykrt_coro_start(space, "coro_ui", "instant", &zero, sizeof(zero), &task) == YK_OK);
    CHECK(ykrt_coro_result(space, task, &result, sizeof(result)) == YK_OK && result == 0);
    CHECK(ykrt_coro_stats(space, &stats) == YK_OK && stats.frames_allocated == 0 && stats.active == 0);
    CHECK(ykrt_coro_release(space, task) == YK_OK);

    DWORD owner = GetCurrentThreadId();
    YkTestDelivery delivery = {0};
    delivery.ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    CHECK(delivery.ready);
    CHECK(ykrt_coro_token_create(space, NULL, NULL, &delivery.token) == YK_OK);
    uint64_t ticket = ykrt_coro_token_id(delivery.token);
    HANDLE worker = CreateThread(NULL, 0, deliver, &delivery, 0, NULL);
    CHECK(worker);

    /* 线程 B 第一次入口已经完全返回，等待期间可独立运行其他脚本与 GC */
    CHECK(ykrt_coro_start(space, "coro_ui", "displayResult", &ticket, sizeof(ticket), &task) == YK_OK);
    CHECK(ykrt_coro_task_state(space, task, &state) == YK_OK && state == YK_TASK_WAITING);
    CHECK(ykrt_coro_stats(space, &stats) == YK_OK && stats.frames_allocated == 2 && stats.active == 1);
    CHECK(ykrt_coro_step(space, task) == YK_ERR_NOT_FOUND);
    CHECK(read_int(space, "coro_io", "events") == 12 && read_int(space, "coro_ui", "shown") == -1);
    CHECK(yk_gc_collect(space) == YK_OK);

    /* 测试夹具仅在此处同步生产者。工作线程没有空间或任务指针，投递本身不进入脚本 */
    CHECK(SetEvent(delivery.ready));
    CHECK(WaitForSingleObject(worker, 10000) == WAIT_OBJECT_0);
    CHECK(CloseHandle(worker) && CloseHandle(delivery.ready));
    CHECK(delivery.producer != owner && delivery.post == YK_OK && delivery.releases == 0);
    CHECK(ykrt_coro_task_state(space, task, &state) == YK_OK && state == YK_TASK_WAITING);
    CHECK(read_int(space, "coro_io", "events") == 12 && read_int(space, "coro_ui", "shown") == -1);
    CHECK(ykrt_coro_post(delivery.token, 99, NULL, NULL) == YK_ERR_DENIED);

    uint32_t steps;
    CHECK(ykrt_coro_pump(space, 0, &steps) == YK_OK && steps == 0);
    CHECK(ykrt_coro_task_state(space, task, &state) == YK_OK && state == YK_TASK_READY);
    if (cancel)
        CHECK(ykrt_coro_cancel(space, task) == YK_OK);
    CHECK(yk_gc_collect(space) == YK_OK);
    CHECK(ykrt_coro_pump(space, 1, &steps) == YK_OK && steps == 1);
    CHECK(delivery.releases == 1 && delivery.released_by == owner);
    CHECK(ykrt_coro_task_state(space, task, &state) == YK_OK && state == (cancel ? YK_TASK_CANCELLED : YK_TASK_DONE));
    CHECK(ykrt_coro_stats(space, &stats) == YK_OK && stats.resumes == 2 && !stats.active && !stats.tickets);
    CHECK(read_int(space, "coro_io", "events") == (cancel ? 124568 : 12345678));
    CHECK(read_int(space, "coro_ui", "shown") == (cancel ? -1 : 42));
    CHECK(ykrt_coro_result(space, task, &result, sizeof(result)) == (cancel ? YK_ERR_DENIED : YK_OK));
    CHECK(result == (cancel ? 0 : 42));
    CHECK(ykrt_coro_release(space, task) == YK_OK);
    CHECK(yk_gc_collect(space) == YK_OK);
    CHECK(yk_space_destroy(space) == YK_OK);
    if (ykrt_coro_post(delivery.token, 17, NULL, NULL) != YK_ERR_DENIED)
        return 1;
    ykrt_coro_token_release(delivery.token);
    return 0;
}

int run_coroutine_workflow(int ui_vm, int io_vm) {
    fprintf(stderr, "[coroutine] UI %s -> fetch %s\n", ui_vm ? "VM" : "AOT", io_vm ? "VM" : "AOT");
    return run_once(ui_vm, io_vm, 0) || run_once(ui_vm, io_vm, 1);
}
