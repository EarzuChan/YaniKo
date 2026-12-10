#include "yaniko/aot.h"

#ifdef _MSC_VER
#include <intrin.h>
#endif

/* 零 CRT 原生模块映像（.ykn）支持对象：供所有 .ykn 链接使用，严禁导入任何系统函数 */

extern const YkModuleDesc* const ykc_image_module_desc;

YkRuntimeApi ykc_rt = {0};
static volatile long ykc_rt_state = 0;

/* MSVC 在使用浮点指令时要求存在 _fltused 符号 */
int _fltused = 0x9875;

#ifdef _MSC_VER
#pragma function(memcpy, memset)
#endif

void* memcpy(void* dst, const void* src, size_t count) {
    return ykc_rt.rt_memcpy(dst, src, count);
}

void* memset(void* dst, int value, size_t count) {
    return ykc_rt.rt_memset(dst, value, count);
}

#ifdef _MSC_VER
__declspec(dllexport)
#endif
const YkModuleDesc* yk_get_module_desc(const YkRuntimeApi* api) {
    if (api == NULL || api->abi_version != YK_RUNTIME_ABI_VERSION || api->table_size != (uint32_t)sizeof(YkRuntimeApi) || api->rt_memcpy == NULL || api->rt_memset == NULL || api->runtime_token == NULL) {
        return NULL;
    }

    for (;;) {
        long prev = _InterlockedCompareExchange(&ykc_rt_state, 1, 0);
        if (prev == 0) {
            api->rt_memcpy(&ykc_rt, api, sizeof(YkRuntimeApi));
            _InterlockedExchange(&ykc_rt_state, 2);
            return ykc_image_module_desc;
        }
        if (prev == 2) {
            /* 已被绑定：若来自同进程另一份 ykrt 实例则拒绝装载 */
            if (ykc_rt.runtime_token != api->runtime_token) {
                return NULL;
            }
            /* 同一份 ykrt（例如宿主额外 LoadLibrary 导致 DLL 未卸载后重载）：刷新槽位与函数表 */
            if (_InterlockedCompareExchange(&ykc_rt_state, 1, 2) == 2) {
                api->rt_memcpy(&ykc_rt, api, sizeof(YkRuntimeApi));
                _InterlockedExchange(&ykc_rt_state, 2);
                return ykc_image_module_desc;
            }
        }
    }
}
