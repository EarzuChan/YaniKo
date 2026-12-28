#ifndef YKRT_CORE_CORO_H
#define YKRT_CORE_CORO_H

#include "core/vm_bridge.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 协程内部调度接口。任务借用到 release 或成功销毁空间，只有完成凭据允许传给工作线程 */
typedef struct YkCoroTask YkCoroTask;
typedef struct YkAsyncToken YkAsyncToken;

typedef enum YkTaskState {
    YK_TASK_RUNNING = 1,
    YK_TASK_READY,
    YK_TASK_WAITING,
    YK_TASK_CANCEL_PENDING,
    YK_TASK_DONE,
    YK_TASK_CANCELLED,
    YK_TASK_PANICKED
} YkTaskState;

typedef struct YkCoroStats {
    uint64_t frames_allocated;
    uint64_t frame_bytes;
    uint64_t resumes;
    uint32_t active;
    uint32_t tickets;
} YkCoroStats;

/* 仅创建成功时转移登记资源的所有权。调用方持有一份凭据引用，使用完毕后释放
 * 等待接管前可由所属线程 abandon，接管后由所属线程在消费、取消、登记帧失败或关闭时归还资源 */
YkStatus ykrt_coro_token_create(YkSpace* space, YkHostCleanupFn release, void* resource, YkAsyncToken** out_token);
uint64_t ykrt_coro_token_id(const YkAsyncToken* token);
void ykrt_coro_token_retain(YkAsyncToken* token);
void ykrt_coro_token_release(YkAsyncToken* token);
YkStatus ykrt_coro_token_abandon(YkSpace* space, uint64_t id);
/* 仅 YK_OK 转移结果所有权。其他返回值由生产者负责释放新结果 */
YkStatus ykrt_coro_post(YkAsyncToken* token, int64_t value, YkHostCleanupFn release, void* payload);

YkStatus ykrt_coro_start(YkSpace* space, const char* module, const char* name, void* args, uint32_t args_size, YkCoroTask** out_task);
YkStatus ykrt_coro_step(YkSpace* space, YkCoroTask* task);
YkStatus ykrt_coro_pump(YkSpace* space, uint32_t budget, uint32_t* out_steps);
YkStatus ykrt_coro_cancel(YkSpace* space, YkCoroTask* task);
YkStatus ykrt_coro_task_state(YkSpace* space, const YkCoroTask* task, YkTaskState* out);
YkStatus ykrt_coro_result(YkSpace* space, const YkCoroTask* task, void* out, uint32_t size);
YkStatus ykrt_coro_release(YkSpace* space, YkCoroTask* task);
YkStatus ykrt_coro_stats(YkSpace* space, YkCoroStats* out);
/* 单帧内存上限，零恢复默认值。超限与分配失败走同一受保护退出 */
YkStatus ykrt_coro_set_frame_limit(YkSpace* space, size_t bytes);

/* 核心与装载器内部使用 */
YkStatus ykrt_coro_check_updates(YkSpace* space, const YkHotSwapOverlayOps* overlay);
YkStatus ykrt_coro_close_space(YkSpace* space);
void ykrt_coro_scan_roots(YkSpace* space, YkRootVisitFn visit, YkVersionVisitFn version, void* ctx);
void ykrt_coro_init_api(YkCoroApi* api);
int ykrt_coro_valid_frame(const YkCoroFrameDesc* desc);

#ifdef __cplusplus
}
#endif
#endif
