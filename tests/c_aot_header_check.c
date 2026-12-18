#include "yaniko/aot.h"
#include "yaniko/bind.h"

_Static_assert(sizeof(YkObjHeader) == 16u, "YkObjHeader must be compressed to 16 bytes");
_Static_assert(sizeof(YkTypeWitness) == 24u, "YkTypeWitness must be 24 bytes");
_Static_assert(offsetof(YkModuleDesc, magic) == 0u, "YkModuleDesc::magic must be the first field");
_Static_assert(offsetof(YkRuntimeApi, abi_version) == 0u, "YkRuntimeApi::abi_version must be the first field");

/* 验证 AOT/VM 支持头可在纯 C11 严格模式下独立编译 */
int yk_c_aot_header_smoke(void) {
    YkFuncInfo info = {"smoke", "smoke.c"};
    YkFrame frame = {0, &info, 1, 0, 0, 0, 0};
    YkFinalizerFn fn = 0;
    YkRuntimeApi api = {0};
    YkNativeReqDesc nat_req = {"host.fn", 0u, 0u, 0, "Unit"};
    YkTypeContractDesc type_desc = {0};
    YkValueArrayDesc val_arr_desc = {"UByte", 0};
    YkNativeHandle nh_sample = {{0, 0}, 0u, 0u, 1ULL, 0, 0};
    YkCallbackParamDesc cb_param = {(uint8_t)YK_TYPE_I32, YK_CB_HFA_NONE, 0u, 4u, 4u, 0u};
    YkCallbackSigDesc cb_sig = {1u, (uint8_t)YK_TYPE_I32, YK_CB_HFA_NONE, 0u, 4u, 0u, 4u, 4u, 4u, &cb_param};
    (void)frame;
    (void)fn;
    (void)api;
    (void)nat_req;
    (void)type_desc;
    (void)val_arr_desc;
    (void)nh_sample;
    (void)cb_sig;
    return 0;
}
