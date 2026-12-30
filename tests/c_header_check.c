#include "yaniko/bind.h"
#include "yaniko/compiler.h"
#include "yaniko/dev.h"
#include "yaniko/plugin.h"
#include "yaniko/runtime.h"

#if YK_COMPILER_ABI_VERSION != 1u
#error "unexpected YK_COMPILER_ABI_VERSION"
#endif

#if YK_DEV_ABI_VERSION != 1u
#error "unexpected YK_DEV_ABI_VERSION"
#endif

#if YK_RUNTIME_ABI_VERSION != 33u
#error "unexpected YK_RUNTIME_ABI_VERSION"
#endif

#if YK_BYTECODE_MAJOR_VERSION != 16u
#error "unexpected YK_BYTECODE_MAJOR_VERSION"
#endif

typedef struct YkSmokeVec2 {
    float x;
    float y;
} YkSmokeVec2;

YK_DEFINE_VALUE_NULLABLE_TYPE(YkSmokeOptI32, int32_t);

typedef struct YkSmokeBox {
    YkSmokeVec2 origin;
    YkSmokeOptI32 tag;
    int32_t count;
    uint8_t active;
} YkSmokeBox;

typedef enum YkSmokeColor {
    YK_SMOKE_RED = 0,
    YK_SMOKE_GREEN = 1
} YkSmokeColor;

typedef struct YkSmokeShape {
    int32_t tag;
    union {
        struct {
            int32_t w;
            int64_t h;
        } rect;
    } payload;
} YkSmokeShape;

static void yk_smoke_native_fn(YkSpace* space, void* args, void* ret) {
    (void)space;
    (void)args;
    (void)ret;
}

static void yk_smoke_closure_fn(YkSpace* space, void* user_data, const void* const* captured_refs, uint32_t captured_ref_count, void* args, void* ret) {
    (void)space;
    (void)user_data;
    (void)captured_refs;
    (void)captured_ref_count;
    (void)args;
    (void)ret;
}

/* 验证纯宿主头文件（含 bind.h 声明式宏）可在 C11 严格模式下不依赖 aot.h 独立编译 */
int yk_c_header_smoke(void) {
    YkCompileOptions opts = {0};
    YkSpace* space = 0;
    YkStackFrameInfo frame_info = {"smoke", "smoke.yk", 1};
    YkGcStats stats = {0};
    const char* param_types[1] = {YK_SIG_INT};
    YkHostFuncSig fn_sig = {0u, 1u, param_types, YK_SIG_INT};
    YkHostFieldSpec field_spec = {"x", YK_SIG_INT, 0u, 4u, 4u};
    YkHostTypeSpec type_spec = {"mod.Pt", YK_HOST_TYPE_STRUCT, YK_HOST_BIND_RAW_LAYOUT, 4u, 4u, 1u, &field_spec, 0u, 0, 0u, 0, 0u, 0, 0u, 0};

    YK_DEFINE_STRUCT(smoke_vec_spec, YkSmokeVec2, "mod.Vec2", YK_FIELD(YkSmokeVec2, x, YK_SIG_FLOAT), YK_FIELD(YkSmokeVec2, y, YK_SIG_FLOAT));
    YK_DEFINE_STRUCT(smoke_box_spec, YkSmokeBox, "mod.Box", YK_FIELD_STRUCT(YkSmokeBox, YkSmokeVec2, origin, "mod.Vec2"), YK_FIELD_T(YkSmokeBox, YkSmokeOptI32, tag, YK_SIG_NULLABLE(YK_SIG_INT)), YK_FIELD(YkSmokeBox, count, YK_SIG_INT),
                     YK_FIELD(YkSmokeBox, active, YK_SIG_BOOL));
    YK_DEFINE_PAYLOADLESS_ENUM(smoke_color_spec, YkSmokeColor, "mod.Color", YK_ENUM_VARIANT0("Red", YK_SMOKE_RED), YK_ENUM_VARIANT0("Green", YK_SMOKE_GREEN));
    YK_DEFINE_ENUM(smoke_shape_spec, YkSmokeShape, "mod.Shape", YK_ENUM_VARIANT0("Dot", 0u),
                   YK_ENUM_VARIANT_INL("Rect", 1u, YK_ENUM_PAYLOAD_FIELD(YkSmokeShape, payload.rect.w, "w", YK_SIG_INT), YK_ENUM_PAYLOAD_FIELD_T(YkSmokeShape, int64_t, payload.rect.h, "h", YK_SIG_LONG)));
    YK_DEFINE_CLASS(smoke_cls_spec, "mod.Window", YK_CTORS(YK_CTOR0(), YK_CTOR(YK_SIG_STRING, "mod.Vec2")),
                    YK_PROPS(YK_PROP_RO("title", YK_SIG_STRING), YK_PROP_RW("size", "mod.Vec2"), YK_PROP_RW("cb", YK_SIG_NULLABLE_FN(YK_SIG_INT, YK_SIG_INT))),
                    YK_METHODS(YK_METHOD0("area", YK_SIG_FLOAT), YK_METHOD("resize", YK_SIG_UNIT, "mod.Vec2")));
    YK_DEFINE_INTERFACE(smoke_iface_spec, "mod.Drawable", YK_NO_PROPS, YK_METHODS(YK_METHOD0("draw", YK_SIG_UNIT)));

    const char* sig_arr = YK_SIG_ARRAY("mod.Vec2");
    const char* sig_inl = YK_SIG_INLINE_ARRAY(YK_SIG_FLOAT, 4);
    const char* sig_fn0 = YK_SIG_FN0(YK_SIG_UNIT);
    const char* sig_nfn0 = YK_SIG_NULLABLE_FN0(YK_SIG_BOOL);
    uint64_t nh_tag = yk_bind_native_tag("SmokeResource");

    int32_t sample_i32 = 42;
    YkHostArg arg_val = YK_ARG_VAL(YK_SIG_INT, sample_i32);
    YkHostArg arg_utf8 = YK_ARG_UTF8("hi", 2u);
    YkHostArg arg_cstr = YK_ARG_CSTR("hello");
    YkHostArg arg_ref = YK_ARG_REF("mod.Widget", 0);

    if (space != 0) {
        void* out_obj = 0;
        YkClosure* out_clo = 0;
        YkFuncHandle* out_fh = 0;
        YkArray* out_arr = 0;
        size_t elem_cnt = 0u;
        (void)YK_BIND_NATIVE_FN0(space, "mod.ping", yk_smoke_native_fn, YK_SIG_UNIT);
        (void)YK_BIND_NATIVE_FN(space, "mod.add", yk_smoke_native_fn, YK_SIG_INT, YK_SIG_INT, YK_SIG_INT);
        (void)YK_PROVIDE_VAL(space, "mod.seed", YK_SIG_INT, sample_i32);
        (void)YK_PROVIDE_CONSTRUCT0(space, "mod.win0", "mod.Window");
        (void)YK_PROVIDE_CONSTRUCT(space, "mod.win1", "mod.Window", YK_ARG_CSTR("main"), YK_ARG_VAL(YK_SIG_INT, sample_i32));
        (void)YK_CONSTRUCT0(space, "mod.Window", &out_obj);
        (void)YK_CONSTRUCT(space, "mod.Window", &sample_i32, &out_obj, YK_SIG_INT);
        (void)YK_CALL_METHOD0(space, "mod.Window", out_obj, "area", YK_SIG_FLOAT, &sample_i32);
        (void)YK_CALL_METHOD(space, "mod.Window", out_obj, "resize", YK_SIG_UNIT, &sample_i32, 0, YK_SIG_INT);
        (void)YK_HOST_CLOSURE0(space, yk_smoke_closure_fn, 0, 0, 0u, 0, &out_clo, YK_SIG_INT);
        (void)YK_HOST_CLOSURE(space, yk_smoke_closure_fn, 0, 0, 0u, 0, &out_clo, YK_SIG_INT, YK_SIG_INT);
        (void)YK_RESOLVE_FUNC0(space, "mod", "ping", YK_SIG_UNIT, &out_fh);
        (void)YK_RESOLVE_FUNC(space, "mod", "eval", YK_SIG_INT, &out_fh, YK_SIG_INT);
        (void)yk_func_handle_call(space, out_fh, &sample_i32, &sample_i32);
        (void)yk_func_handle_release(space, out_fh);
        (void)YK_CALL_FUNC0(space, "mod", "ping", YK_SIG_UNIT, 0);
        (void)YK_CALL_FUNC(space, "mod", "eval", YK_SIG_INT, &sample_i32, &sample_i32, YK_SIG_INT);
        (void)YK_UNBIND_CALL0(space, "mod", "ping", YK_SIG_UNIT);
        (void)YK_UNBIND_CALL(space, "mod", "eval", YK_SIG_INT, YK_SIG_INT);
        (void)YK_CLOSURE_CALL0(space, out_clo, YK_SIG_INT, &sample_i32);
        (void)YK_CLOSURE_CALL(space, out_clo, YK_SIG_INT, &sample_i32, &sample_i32, YK_SIG_INT);
        (void)yk_space_call_test_entry(space, "mod", "ykTestEntry0");
        (void)YK_ARRAY_NEW_VALUES(space, "mod.Vec2", 0, 0, &out_arr);
        (void)YK_ARRAY_DATA_RO(YkSmokeVec2, space, out_arr, "mod.Vec2", &elem_cnt);
        (void)YK_ARRAY_DATA_MUT(YkSmokeVec2, space, out_arr, "mod.Vec2", &elem_cnt);
        void* nh_raw = 0;
        (void)YK_NATIVE_HANDLE_GET(space, 0, nh_tag, &nh_raw);
        (void)YK_NATIVE_HANDLE_TAKE(space, 0, nh_tag, &nh_raw);
    }

    YkStatus (*fn_provide_val)(YkSpace*, const char*, const char*, const void*, size_t) = yk_space_provide_val;
    YkStatus (*fn_provide_ref)(YkSpace*, const char*, const char*, void*) = yk_space_provide_ref;
    YkStatus (*fn_provide_ctor)(YkSpace*, const char*, const char*, uint32_t, const YkHostArg*) = yk_space_provide_construct;
    YkStatus (*fn_construct)(YkSpace*, const char*, uint32_t, const char* const*, void*, void*) = yk_space_construct;
    YkStatus (*fn_get_prop)(YkSpace*, const char*, const void*, const char*, const char*, void*) = yk_space_get_prop;
    YkStatus (*fn_set_prop)(YkSpace*, const char*, void*, const char*, const char*, const void*) = yk_space_set_prop;
    YkStatus (*fn_call_method)(YkSpace*, const char*, void*, const char*, uint32_t, const char* const*, const char*, void*, void*) = yk_space_call_method;
    YkStatus (*fn_pin_thread)(YkSpace*) = yk_space_pin_current_thread;
    YkStatus (*fn_unpin_thread)(YkSpace*) = yk_space_unpin_thread;
    uint32_t (*fn_get_pinned_tid)(const YkSpace*) = yk_space_get_pinned_thread_id;
    YkNativeHandle* (*fn_nh_new)(YkSpace*, uint64_t, void*, YkFinalizerFn) = yk_native_handle_new;
    YkStatus (*fn_nh_get)(YkSpace*, const YkNativeHandle*, uint64_t, void**) = yk_native_handle_get;
    YkStatus (*fn_nh_take)(YkSpace*, YkNativeHandle*, uint64_t, void**) = yk_native_handle_take;
    YkStatus (*fn_nh_tag)(YkSpace*, const YkNativeHandle*, uint64_t*) = yk_native_handle_tag;
    YkArray* (*fn_byte_arr_new)(YkSpace*, const uint8_t*, int32_t) = yk_byte_array_new;
    YkStatus (*fn_val_arr_new)(YkSpace*, const char*, int32_t, const void*, YkArray**) = yk_array_new_values;
    int32_t (*fn_arr_len)(const YkArray*) = yk_array_len;
    const void* (*fn_arr_ro)(YkSpace*, const YkArray*, const char*, size_t*) = yk_array_data_ro;
    void* (*fn_arr_mut)(YkSpace*, YkArray*, const char*, size_t*) = yk_array_data_mut;
    YkStatus (*fn_vroot_create)(YkSpace*, const char*, const void*, YkValueRoot**) = yk_value_root_create;
    YkStatus (*fn_arg_root)(YkSpace*, const char*, const void*, size_t, YkValueRoot**) = yk_call_arg_root_create;
    const void* (*fn_vroot_get)(const YkValueRoot*) = yk_value_root_get;
    YkStatus (*fn_vroot_set)(YkValueRoot*, const void*) = yk_value_root_set;
    YkStatus (*fn_vroot_destroy)(YkValueRoot*) = yk_value_root_destroy;
    YkStatus (*fn_sp_destroy)(YkSpace*) = yk_space_destroy;
    YkStatus (*fn_set_hook)(YkSpace*, YkPanicHookFn, void*) = yk_space_set_panic_hook;
    YkStatus (*fn_set_frames)(YkSpace*, uint32_t) = yk_space_set_vm_max_frames;
    YkStatus (*fn_set_ext)(YkSpace*, int) = yk_space_set_external_enabled;
    YkStatus (*fn_root_add)(YkSpace*, void*) = yk_root_add;
    YkStatus (*fn_root_rm)(YkSpace*, void*) = yk_root_remove;
    YkStatus (*fn_gc)(YkSpace*) = yk_gc_collect;
    YkStatus (*fn_gc_stress)(YkSpace*, int) = yk_space_set_gc_stress;
    YkStatus (*fn_bind_ex)(YkSpace*, const char*, YkNativeExFn, void*, YkHostCleanupFn, const YkHostFuncSig*) = yk_space_bind_native_ex;
    YkStatus (*fn_set_ctx)(YkSpace*, const void*, void*, YkHostCleanupFn) = yk_space_set_host_context;
    YkStatus (*fn_try_get_ctx)(const YkSpace*, const void*, void**) = yk_space_try_get_host_context;
    void* (*fn_get_ctx)(const YkSpace*, const void*) = yk_space_get_host_context;
    YkStatus (*fn_copy_val)(YkSpace*, YkSpace*, const char*, const void*, void*) = yk_space_copy_value;
    YkStatus (*fn_host_clo)(YkSpace*, const YkHostFuncSig*, YkHostClosureFn, void*, YkHostCleanupFn, uint32_t, void* const*, YkClosure**) = yk_closure_from_host;
    YkStatus (*fn_clo_call)(YkSpace*, YkClosure*, const YkHostFuncSig*, void*, void*) = yk_closure_call;
    YkStatus (*fn_res_func)(YkSpace*, const char*, const char*, const YkHostFuncSig*, YkFuncHandle**) = yk_space_resolve_func;
    YkStatus (*fn_fh_rel)(YkSpace*, YkFuncHandle*) = yk_func_handle_release;
    YkStatus (*fn_fh_call)(YkSpace*, YkFuncHandle*, void*, void*) = yk_func_handle_call;
    YkStatus (*fn_sp_call)(YkSpace*, const char*, const char*, const YkHostFuncSig*, void*, void*) = yk_space_call;
    YkStatus (*fn_sp_unbind)(YkSpace*, const char*, const char*, const YkHostFuncSig*) = yk_space_unbind_call;
    YkStatus (*fn_sp_test)(YkSpace*, const char*, const char*) = yk_space_call_test_entry;
    YkBytecodePatch smoke_patch = {0, 0u};
    YkStatus (*fn_hot_replace_mods)(YkSpace*, const YkBytecodePatch*, size_t) = yk_space_hot_replace_modules;
    YkStatus (*fn_hot_replace_mod)(YkSpace*, const uint8_t*, size_t) = yk_space_hot_replace_module;
    YkDevSessionOptions dev_opts = {0, 0u, 0, 0u};
    YkDevDepSpec dev_dep = {"lib", 1};
    YkDevModuleSpec dev_mod = {"app", 0, 0, 0u, 0, 0u, &dev_dep, 1u};
    YkDevAotModuleSpec dev_aot = {"aot_app", 0, &dev_dep, 1u};
    YkDevSession* (*fn_dev_create)(YkSpace*, const YkDevSessionOptions*) = yk_dev_session_create;
    void (*fn_dev_destroy)(YkDevSession*) = yk_dev_session_destroy;
    const char* (*fn_dev_last_err)(const YkDevSession*) = yk_dev_last_error;
    const YkDevEvent* (*fn_dev_last_ev)(const YkDevSession*) = yk_dev_last_event;
    uint64_t (*fn_dev_gen)(const YkDevSession*) = yk_dev_generation;
    YkStatus (*fn_dev_add_bc)(YkDevSession*, const YkDevModuleSpec*) = yk_dev_add_bytecode_module;
    YkStatus (*fn_dev_reg_aot)(YkDevSession*, const YkDevAotModuleSpec*) = yk_dev_register_aot_module;
    YkStatus (*fn_dev_load)(YkDevSession*) = yk_dev_load_modules;
    YkStatus (*fn_dev_set_src)(YkDevSession*, const char*, const YkSourceFile*, size_t) = yk_dev_set_module_sources;
    YkStatus (*fn_dev_notify)(YkDevSession*, const char*) = yk_dev_notify_file_changed;
    void (*fn_dev_cb)(YkDevSession*, YkDevEventFn, void*) = yk_dev_set_event_callback;
    YkDevStatus (*fn_dev_poll)(YkDevSession*, const YkDevEvent**) = yk_dev_poll;
    YkDevStatus (*fn_dev_wait_poll)(YkDevSession*, uint32_t, const YkDevEvent**) = yk_dev_wait_and_poll;
    (void)fn_sp_destroy;
    (void)fn_set_hook;
    (void)fn_set_frames;
    (void)fn_set_ext;
    (void)fn_root_add;
    (void)fn_root_rm;
    (void)fn_gc;
    (void)fn_gc_stress;
    (void)fn_bind_ex;
    (void)fn_set_ctx;
    (void)fn_try_get_ctx;
    (void)fn_get_ctx;
    (void)opts;
    (void)frame_info;
    (void)stats;
    (void)fn_sig;
    (void)type_spec;
    (void)smoke_vec_spec;
    (void)smoke_box_spec;
    (void)smoke_color_spec;
    (void)smoke_shape_spec;
    (void)smoke_cls_spec;
    (void)smoke_iface_spec;
    (void)sig_arr;
    (void)sig_inl;
    (void)sig_fn0;
    (void)sig_nfn0;
    (void)nh_tag;
    (void)arg_val;
    (void)arg_utf8;
    (void)arg_cstr;
    (void)arg_ref;
    (void)fn_provide_val;
    (void)fn_provide_ref;
    (void)fn_provide_ctor;
    (void)fn_construct;
    (void)fn_get_prop;
    (void)fn_set_prop;
    (void)fn_call_method;
    (void)fn_pin_thread;
    (void)fn_unpin_thread;
    (void)fn_get_pinned_tid;
    (void)fn_nh_new;
    (void)fn_nh_get;
    (void)fn_nh_take;
    (void)fn_nh_tag;
    (void)fn_byte_arr_new;
    (void)fn_val_arr_new;
    (void)fn_arr_len;
    (void)fn_arr_ro;
    (void)fn_arr_mut;
    (void)fn_vroot_create;
    (void)fn_arg_root;
    (void)fn_vroot_get;
    (void)fn_vroot_set;
    (void)fn_vroot_destroy;
    (void)fn_copy_val;
    (void)fn_host_clo;
    (void)fn_clo_call;
    (void)fn_res_func;
    (void)fn_fh_rel;
    (void)fn_fh_call;
    (void)fn_sp_call;
    (void)fn_sp_unbind;
    (void)fn_sp_test;
    (void)smoke_patch;
    (void)fn_hot_replace_mods;
    (void)fn_hot_replace_mod;
    (void)dev_opts;
    (void)dev_mod;
    (void)dev_aot;
    (void)fn_dev_create;
    (void)fn_dev_destroy;
    (void)fn_dev_last_err;
    (void)fn_dev_last_ev;
    (void)fn_dev_gen;
    (void)fn_dev_add_bc;
    (void)fn_dev_reg_aot;
    (void)fn_dev_load;
    (void)fn_dev_set_src;
    (void)fn_dev_notify;
    (void)fn_dev_cb;
    (void)fn_dev_poll;
    (void)fn_dev_wait_poll;

    YkPrecompiledDep pre_dep = {0};
    YkCompileModuleExOptions mod_ex_opts = {0};
    YkDevYklibModuleSpec dev_yklib = {0};
    YkStatus (*fn_yklib_val)(const uint8_t*, size_t, char*, size_t, char*, size_t) = yk_yklib_validate;
    YkStatus (*fn_yklib_ext_bc)(const uint8_t*, size_t, const uint8_t**, size_t*, char*, size_t) = yk_yklib_extract_bytecode;
    YkStatus (*fn_yklib_ext_aot)(const uint8_t*, size_t, YkRuntimeArch, const uint8_t**, size_t*, char*, size_t) = yk_yklib_extract_aot;
    YkStatus (*fn_space_load_yklib)(YkSpace*, const uint8_t*, size_t, int, char*, size_t) = yk_space_load_yklib;
    YkStatus (*fn_space_load_yklib_file)(YkSpace*, const char*, int, char*, size_t) = yk_space_load_yklib_file;
    YkCompileResult* (*fn_compile_mod_yklibs)(const YkCompileModuleExOptions*) = yk_compile_module_with_yklibs;
    YkCompileResult* (*fn_compile_linked_yklibs)(const YkCompileModuleExOptions*, const YkPluginPass*, size_t, const YkCompileResult* const*) = yk_compile_linked_with_yklibs;
    YkStatus (*fn_dev_add_yklib)(YkDevSession*, const YkDevYklibModuleSpec*) = yk_dev_add_yklib_module;
    (void)pre_dep;
    (void)mod_ex_opts;
    (void)dev_yklib;
    (void)fn_yklib_val;
    (void)fn_yklib_ext_bc;
    (void)fn_yklib_ext_aot;
    (void)fn_space_load_yklib;
    (void)fn_space_load_yklib_file;
    (void)fn_compile_mod_yklibs;
    (void)fn_compile_linked_yklibs;
    (void)fn_dev_add_yklib;
    return 0;
}
