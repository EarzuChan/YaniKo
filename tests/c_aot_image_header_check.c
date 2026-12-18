#define YK_AOT_IMAGE 1
#include <stddef.h>
#include <stdint.h>
#include "yaniko/aot.h"

/* 验证 aot.h 在 YK_AOT_IMAGE 映像编译模式下可在纯 C11 严格模式下无警告编译 */
int yk_c_aot_image_header_smoke(YkSpace* sp, double a, double b) {
    if (sp == NULL) {
        yk_panic(sp, "smoke");
    }
    double r = fmod(a, b);
    uint32_t slot = YK_MODULE_SLOT;
    YkTypeWitness w = yk_derive_nullable_witness(yk_make_type_witness(YK_STRING_TYPE_ID, "String", 0u));
    YkCallbackSigDesc cb_sig = {0u, (uint8_t)YK_TYPE_UNIT, YK_CB_HFA_NONE, 0u, 1u, 0u, 0u, 0u, 1u, NULL};
    void* (*cb_alloc_fn)(YkSpace*, YkClosure*, const YkCallbackSigDesc*, uint8_t) = yk_callback_alloc;
    (void)r;
    (void)slot;
    (void)w;
    (void)cb_sig;
    (void)cb_alloc_fn;
    return 0;
}
