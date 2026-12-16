#include "yaniko/compiler.h"
#include "yaniko/plugin.h"
#include "yaniko/runtime.h"

/* 验证纯宿主头文件可在 C11 严格模式下不依赖 aot.h 独立编译 */
int yk_c_header_smoke(void) {
    YkCompileOptions opts = {0};
    YkSpace* space = 0;
    YkStackFrameInfo frame_info = {"smoke", "smoke.yk", 1};
    YkGcStats stats = {0};
    (void)opts;
    (void)space;
    (void)frame_info;
    (void)stats;
    return 0;
}
