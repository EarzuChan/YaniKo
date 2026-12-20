#include "yaniko/aot.h"
#include "yaniko/bind.h"

_Static_assert(sizeof(YkObjHeader) == 16u, "YkObjHeader must be compressed to 16 bytes");
_Static_assert(sizeof(YkTypeWitness) == 24u, "YkTypeWitness must be 24 bytes");
_Static_assert(offsetof(YkModuleDesc, magic) == 0u, "YkModuleDesc::magic must be the first field");
_Static_assert(offsetof(YkRuntimeApi, abi_version) == 0u, "YkRuntimeApi::abi_version must be the first field");
_Static_assert(sizeof(YkFrame) == 48u, "YkFrame carries the executing instance id inside existing padding");
_Static_assert(sizeof(YkAotImportSlot) == 16u, "YkAotImportSlot is { fn, call_inst_id }");

/* 验证 AOT/VM 支持头可在纯 C11 严格模式下独立编译 */
int yk_c_aot_header_smoke(void) {
    YkFuncInfo info = {"smoke", "smoke.c"};
    YkFrame frame = {0, &info, 1, 0, 0, 0, 0u, 0};
    YkAotImportSlot import_slot = {0, 1u, 0u};
    YkModuleInitFn init_fn = 0;
    YkAotFuncFn aot_fn = 0;
    YkFinalizerFn fn = 0;
    YkRuntimeApi api = {0};
    YkNativeReqDesc nat_req = {"host.fn", 0u, 0u, 0, "Unit"};
    YkTypeContractDesc type_desc = {0};
    YkValueArrayDesc val_arr_desc = {"UByte", 0};
    YkNativeHandle nh_sample = {{0, 0}, 0u, 0u, 1ULL, 0, 0};
    YkCallbackParamDesc cb_param = {(uint8_t)YK_TYPE_I32, YK_CB_HFA_NONE, 0u, 4u, 4u, 0u};
    YkCallbackSigDesc cb_sig = {1u, (uint8_t)YK_TYPE_I32, YK_CB_HFA_NONE, 0u, 4u, 0u, 4u, 4u, 4u, &cb_param};
    YkHostExportFuncDesc host_fn_desc = {"mod.fn", "fn", 1u, 0u, 0u, 0u, 0, "Unit", "fn#v2#_", 1ULL};
    YkTestEntryDesc test_entry_desc = {"ykTestEntry0", 0};
    YkClosure clo_sample = {{0, 0}, 0u, 0u, 0, 0, 0, "Fn()->Unit", YK_CLOSURE_ORIGIN_AOT, 1u};
    (void)frame;
    (void)import_slot;
    (void)init_fn;
    (void)aot_fn;
    (void)fn;
    (void)api;
    (void)nat_req;
    (void)type_desc;
    (void)val_arr_desc;
    (void)nh_sample;
    (void)cb_sig;
    (void)host_fn_desc;
    (void)test_entry_desc;
    (void)clo_sample;
    return 0;
}
