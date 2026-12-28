#include "yaniko/detail/coroutine.h"

#if !defined(__clang__) && defined(_MSC_VER)
#include <intrin.h>
#endif

/* 零 CRT 原生模块映像（.ykn）支持对象：供所有 .ykn 链接使用，严禁导入任何系统函数 */

extern const YkModuleDesc* const ykc_image_module_desc;
/* 旧版生成 C 仍可与新支持对象重链，缺少的字段证据必须与一张已知为空的表区分 */
extern const YkImageWitnessTable* const ykc_image_witnesses;
const YkImageWitnessTable* const ykc_legacy_witnesses = NULL;
#pragma comment(linker, "/alternatename:ykc_image_witnesses=ykc_legacy_witnesses")

YkRuntimeApi ykc_rt = {0};
YkCoroApi ykc_coro = {0};
#ifndef YK_M6EX2
static const char* (*g_intern_type_name)(YkSpace*, const char*) = NULL;

const char* ykc_intern_type_name(YkSpace* space, const char* name) {
    /* 老的 ABI 29 宿主没有驻留服务，其不可替换的映像仍按原规则使用常量名 */
    return g_intern_type_name ? g_intern_type_name(space, name) : name;
}
#endif
static volatile long ykc_rt_state = 0;

/* Windows-MSVC 目标在使用浮点指令时要求存在 _fltused 符号 */
int _fltused = 0x9875;

#if defined(__clang__)
/*
 * 轻量 __chkstk 汇编实现（遵循 Windows MSVC ABI，源自 LLVM compiler-rt 约定）：
 * - x64：入参 rax 为字节数，按 4KB 逐页向下触碰探测，不修改 rsp，保留全部通用寄存器；
 * - ARM64：入参 x15 单位为 16 字节（实际字节数 = x15 << 4），以 x16/x17 按 4KB 逐页探测，不修改 sp。
 */
/* clang-format off */
#if defined(__x86_64__)
__extension__ __asm__(
    ".text\n"
    ".globl __chkstk\n"
    ".def __chkstk; .scl 2; .type 32; .endef\n"
    "__chkstk:\n"
    "    pushq %rcx\n"
    "    pushq %rax\n"
    "    cmpq $0x1000, %rax\n"
    "    leaq 24(%rsp), %rcx\n"
    "    jb 1f\n"
    "2:\n"
    "    subq $0x1000, %rcx\n"
    "    testb $0, (%rcx)\n"
    "    subq $0x1000, %rax\n"
    "    cmpq $0x1000, %rax\n"
    "    ja 2b\n"
    "1:\n"
    "    subq %rax, %rcx\n"
    "    testb $0, (%rcx)\n"
    "    popq %rax\n"
    "    popq %rcx\n"
    "    retq\n");
#elif defined(__aarch64__)
__extension__ __asm__(
    ".text\n"
    ".p2align 2\n"
    ".globl __chkstk\n"
    ".def __chkstk; .scl 2; .type 32; .endef\n"
    "__chkstk:\n"
    "    lsl x16, x15, #4\n"
    "    mov x17, sp\n"
    "1:\n"
    "    sub x17, x17, #0x1000\n"
    "    subs x16, x16, #0x1000\n"
    "    ldr xzr, [x17]\n"
    "    b.gt 1b\n"
    "    ret\n");
#else
#error "Unsupported architecture for __chkstk in image_support.c"
#endif
/* clang-format on */
#endif

#if !defined(__clang__) && defined(_MSC_VER)
#pragma function(memcpy, memset)
#endif

void* memcpy(void* dst, const void* src, size_t count) {
    return ykc_rt.rt_memcpy(dst, src, count);
}

void* memset(void* dst, int value, size_t count) {
    return ykc_rt.rt_memset(dst, value, count);
}

static long state_cmpxchg(volatile long* ptr, long desired, long expected) {
#if defined(__clang__) || defined(__GNUC__)
    long exp = expected;
    __atomic_compare_exchange_n(ptr, &exp, desired, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    return exp;
#elif defined(_MSC_VER)
    return _InterlockedCompareExchange(ptr, desired, expected);
#else
#error "Unsupported compiler for atomic operations in image_support.c"
#endif
}

static void state_store(volatile long* ptr, long val) {
#if defined(__clang__) || defined(__GNUC__)
    __atomic_store_n(ptr, val, __ATOMIC_RELEASE);
#elif defined(_MSC_VER)
    _InterlockedExchange(ptr, val);
#else
#error "Unsupported compiler for atomic operations in image_support.c"
#endif
}

#if defined(_MSC_VER) || defined(__clang__)
__declspec(dllexport)
#endif
const YkModuleDesc* yk_get_module_desc(const YkRuntimeApi* api) {
    if (api == NULL) {
        return NULL;
    }
    const int experimental = ykc_image_module_desc->abi_version == YK_CORO_ABI_VERSION;
    if (api->abi_version != ykc_image_module_desc->abi_version || (!experimental && api->abi_version != YK_RUNTIME_ABI_VERSION)) {
        return ykc_image_module_desc;
    }
    const YkImageServices* services = NULL;
    const YkCoroApi* coro = NULL;
    if (experimental || api->table_size != sizeof(YkRuntimeApi)) {
        if (api->table_size != (experimental ? sizeof(YkCoroRuntimeApi) : sizeof(YkImageServices)) || api->reserved0 != YK_IMAGE_SERVICES_TAG)
            return NULL;
        services = (const YkImageServices*)api;
#ifndef YK_M6EX2
        if (!services->intern_type_name)
            return NULL;
#endif
        if (experimental) {
            coro = &((const YkCoroRuntimeApi*)api)->coro;
            if (!coro->yield_now || !coro->wait_token || !coro->checkpoint || !ykc_image_witnesses || !services->witnesses_out)
                return NULL;
        }
    } else if (api->reserved0 == YK_IMAGE_SERVICES_TAG) {
        return NULL;
    }
    if (!api->rt_memcpy || !api->rt_memset || !api->runtime_token)
        return NULL;

    for (;;) {
        long prev = state_cmpxchg(&ykc_rt_state, 1, 0);
        if (prev == 0) {
            api->rt_memcpy(&ykc_rt, api, sizeof(YkRuntimeApi));
#ifndef YK_M6EX2
            if (services)
                g_intern_type_name = services->intern_type_name;
#endif
            if (coro)
                api->rt_memcpy(&ykc_coro, coro, sizeof(ykc_coro));
            state_store(&ykc_rt_state, 2);
            break;
        }
        if (prev == 2) {
            /* 已被绑定：若来自同进程另一份 ykrt 实例则拒绝装载 */
            if (ykc_rt.runtime_token != api->runtime_token) {
                return NULL;
            }
            /* 同一份 ykrt 重复握手：函数表与实例无关，绑定后只读，直接复用 */
            break;
        }
    }
    if (services && services->witnesses_out)
        *services->witnesses_out = ykc_image_witnesses;
    return ykc_image_module_desc;
}
