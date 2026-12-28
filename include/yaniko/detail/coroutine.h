#ifndef YANIKO_DETAIL_CORO_H
#define YANIKO_DETAIL_CORO_H

/* 协程私有实验映像。仅供配套编译器、运行时与生成的独立 C11 映像使用 */
#include "yaniko/detail/image_services.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 私有修订必须精确匹配，不能按正式字节码的小版本兼容规则读取 */
#ifdef YK_M6EX2
#define YK_CORO_ABI_VERSION 0x4D580004u
#define YK_CORO_YKB_MAJOR 0x4D58u
#define YK_CORO_YKB_MINOR 4u
#else
#define YK_CORO_ABI_VERSION 0x4D370003u
#define YK_CORO_YKB_MAJOR 0x4D37u
#define YK_CORO_YKB_MINOR 3u
#endif
#define YK_CORO_MAX_ALIGN 4096u

typedef enum YkCoroSignal {
    YK_CORO_RETURNED = 1,
    YK_CORO_SUSPENDED = 2,
    YK_CORO_CANCELLING = 3,
    YK_CORO_PANIC = 4
} YkCoroSignal;

/* 值的物理布局和扫描方式由同一份 LIR 产生。纯值的 gc_type 为空 */
typedef struct YkCoroValue {
    uint32_t size;
    uint32_t align;
    const YkTypeDesc* gc_type;
} YkCoroValue;

typedef struct YkCoroSlot {
    uint32_t local;
    uint32_t offset;
    YkCoroValue value;
    uint32_t is_witness;
} YkCoroSlot;

typedef void (*YkCoroResumeFn)(YkSpace* space, uint32_t inst_id, uint32_t state, const void* payload, YkCoroSignal mode, void* ret);

typedef struct YkCoroFrameDesc {
    uint32_t function_id;
    uint32_t state;
    uint32_t payload_size;
    uint32_t payload_align;
    uint32_t slot_count;
    const YkCoroSlot* slots;
    /* 被等待表达式的返回槽，子级退出时直接写入父级的缓冲区 */
    uint32_t result_offset;
    YkCoroValue result;
    /* 本函数最终返回给父级或宿主的值，拼接续体时核对写入布局 */
    YkCoroValue return_value;
    uint32_t dependency_count;
    const char* const* dependencies;
    YkCoroResumeFn resume;
} YkCoroFrameDesc;

typedef struct YkCoroEntry {
    const char* name;
    uint32_t function_id;
    uint32_t args_size;
    YkCoroValue result;
    YkAotFuncFn start;
} YkCoroEntry;

typedef struct YkCoroModuleDesc {
    YkModuleDesc base;
    uint32_t entry_count;
    const YkCoroEntry* entries;
} YkCoroModuleDesc;

typedef struct YkCoroApi {
    void (*yield_now)(YkSpace* space);
    void (*wait_token)(YkSpace* space, uint64_t token);
    YkCoroSignal (*checkpoint)(YkSpace* space, uint32_t inst_id, const YkCoroFrameDesc* desc, void** payload);
} YkCoroApi;

/* 协程服务只用于实验版本，不允许回退到 ABI 29 的长表或短表 */
typedef struct YkCoroRuntimeApi {
    YkImageServices services;
    YkCoroApi coro;
} YkCoroRuntimeApi;

#ifdef YK_AOT_IMAGE
extern YkCoroApi ykc_coro;
#endif

#ifdef __cplusplus
}
#endif
#endif
