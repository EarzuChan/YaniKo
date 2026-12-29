#include "yaniko/aot.h"
#include "yaniko/bind.h"

_Static_assert(sizeof(YkObjHeader) == 16u, "YkObjHeader must be compressed to 16 bytes");
_Static_assert(sizeof(YkTypeContext) == sizeof(void*), "YkTypeContext must occupy one pointer");
_Static_assert(offsetof(YkModuleDesc, magic) == 0u, "YkModuleDesc::magic must be the first field");
_Static_assert(offsetof(YkRuntimeApi, abi_version) == 0u, "YkRuntimeApi::abi_version must be the first field");
_Static_assert(sizeof(YkFrame) == 48u, "YkFrame carries the executing instance id inside existing padding");
_Static_assert(sizeof(YkAotImportSlot) == 16u, "YkAotImportSlot is { fn, call_inst_id }");
_Static_assert((YK_OBJ_FLAG_CTOR_FAILED | YK_OBJ_FLAG_SOURCE_FAILED) == 6u && (YK_OBJ_DESC_MASK & 7u) == 0u, "object state bits sit beside the GC mark below the 8-byte aligned descriptor");
_Static_assert(offsetof(YkTypeDesc, decl_module) > offsetof(YkTypeDesc, aot_inst_id), "declaring module follows image id");
_Static_assert(offsetof(YkModuleDesc, type_reps) > offsetof(YkModuleDesc, type_descs), "YkModuleDesc ends with the representation table (ABI 22)");

/* 验证 AOT/VM 支持头可在纯 C11 严格模式下独立编译 */
int yk_c_aot_header_smoke(void) {
    YkFuncInfo info = {"smoke", "smoke.c"};
    YkFrame frame = {0, &info, 1, 0, 0, 0, 0u, 0};
    YkAotImportSlot import_slot = {0, 1u, 0u};
    YkModuleInitFn init_fn = 0;
    YkAotFuncFn aot_fn = 0;
    YkFinalizerFn fn = 0;
    YkRuntimeApi api = {0};
    YkNativeReqDesc nat_req = {"host.fn", 0u, 0u, 0u, 0, "Unit", 0};
    YkTypeContractDesc type_desc = {0};
    YkValueArrayDesc val_arr_desc = {"UByte", 0};
    YkNativeHandle nh_sample = {{0, 0}, 0u, 0u, 1ULL, 0, 0};
    YkCallbackParamDesc cb_param = {(uint8_t)YK_TYPE_I32, YK_CB_HFA_NONE, 0u, 4u, 4u, 0u};
    YkCallbackSigDesc cb_sig = {1u, (uint8_t)YK_TYPE_I32, YK_CB_HFA_NONE, 0u, 4u, 0u, 4u, 4u, 4u, &cb_param};
    YkHostExportFuncDesc host_fn_desc = {"mod.fn", "fn", 1u, 0u, 0u, 0u, 0u, 0, "Unit", "fn#v2#_", 1ULL};
    YkTestEntryDesc test_entry_desc = {"ykTestEntry0", 0};
    YkClosure clo_sample = {{0, 0}, 0u, 0u, 0, 0, 0, "Fn()->Unit", YK_CLOSURE_ORIGIN_AOT, 1u};
    YkTypeRepDesc rep_sample = {1ULL, 2ULL, "mod.Type"};
    void (*ctor_enter_fn)(YkSpace*, void*) = yk_ctor_enter;
    void (*ctor_leave_fn)(YkSpace*) = yk_ctor_leave;
    void (*guard_failed_fn)(YkSpace*, const void*, const char*) = yk_obj_guard_failed;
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
    (void)rep_sample;
    (void)ctor_enter_fn;
    (void)ctor_leave_fn;
    (void)guard_failed_fn;
    return 0;
}
