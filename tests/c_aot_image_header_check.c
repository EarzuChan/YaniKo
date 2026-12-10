#define YK_AOT_IMAGE 1
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "yaniko/aot.h"

/* 验证 aot.h 在 YK_AOT_IMAGE 映像编译模式下可在纯 C11 严格模式下无警告编译 */
int yk_c_aot_image_header_smoke(YkSpace* sp, double a, double b) {
    if (sp == NULL) {
        yk_panic(sp, "smoke");
    }
    double r = fmod(a, b);
    uint32_t slot = YK_MODULE_SLOT;
    (void)r;
    (void)slot;
    return 0;
}
