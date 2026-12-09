#include "yaniko/compiler.h"
#include "yaniko/runtime.h"

/* 验证对外头文件可在纯 C11 严格模式下独立编译 */
int yk_c_header_smoke(void) {
    YkCompileOptions opts = {0};
    YkFuncInfo info = {"smoke", "smoke.c"};
    YkFrame frame = {0, &info, 1, 0, 0};
    (void)opts;
    (void)frame;
    return 0;
}
