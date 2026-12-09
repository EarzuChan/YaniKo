#include "yaniko/aot.h"

_Static_assert(sizeof(YkObjHeader) == 16u, "YkObjHeader must be compressed to 16 bytes");

/* 验证 AOT/VM 支持头可在纯 C11 严格模式下独立编译 */
int yk_c_aot_header_smoke(void) {
    YkFuncInfo info = {"smoke", "smoke.c"};
    YkFrame frame = {0, &info, 1, 0, 0};
    YkFinalizerFn fn = 0;
    (void)frame;
    (void)fn;
    return 0;
}
