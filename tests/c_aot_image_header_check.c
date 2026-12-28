#define YK_AOT_IMAGE 1
#include <stddef.h>
#include <stdint.h>
#include "yaniko/aot.h"
#include "yaniko/detail/coroutine.h"

_Static_assert(offsetof(YkCoroRuntimeApi, services) == 0 && offsetof(YkImageServices, base) == 0, "runtime prefix");
_Static_assert(offsetof(YkCoroModuleDesc, base) == 0, "module prefix");

/* 验证 aot.h 在 YK_AOT_IMAGE 映像编译模式下可在纯 C11 严格模式下无警告编译 */
int yk_c_aot_image_header_smoke(YkSpace* sp, double a, double b) {
    if (sp == NULL) {
        yk_panic(sp, "smoke");
    }
    double r = fmod(a, b);
    const YkAotImportSlot* (*import_get_fn)(YkSpace*, uint32_t, uint32_t) = yk_space_import_get;
    void* (*aot_alloc_fn)(YkSpace*, uint32_t, const YkTypeDesc*, size_t) = yk_aot_alloc;
#ifdef YK_M6EX2
    YkTypeWitness w = yk_nullable_context(sp, yk_type_context(sp, YK_STRING_TYPE_ID, "String", 0u));
#else
    YkTypeWitness w = yk_derive_nullable_witness(yk_make_type_witness(YK_STRING_TYPE_ID, "String", 0u));
#endif
    YkCallbackSigDesc cb_sig = {0u, (uint8_t)YK_TYPE_UNIT, YK_CB_HFA_NONE, 0u, 1u, 0u, 0u, 0u, 1u, NULL};
    void* (*cb_alloc_fn)(YkSpace*, YkClosure*, const YkCallbackSigDesc*, uint8_t) = yk_callback_alloc;
    YkClosure* (*clo_new_fn)(YkSpace*, uint32_t, YkClosureEntryFn, void*, uint32_t, const char*) = yk_aot_closure_new;
    if (sp != NULL && (((const YkObjHeader*)sp)->desc_and_mark & YK_OBJ_FLAG_CTOR_FAILED) != 0u) {
        yk_ctor_enter(sp, NULL);
        yk_ctor_leave(sp);
        yk_obj_guard_failed(sp, NULL, "smoke");
    }
    (void)r;
    (void)import_get_fn;
    (void)aot_alloc_fn;
    (void)w;
    (void)cb_sig;
    (void)cb_alloc_fn;
    (void)clo_new_fn;
    return 0;
}
