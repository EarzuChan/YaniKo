#include "../coroutine/workflow.h"
#include "yaniko/bind.h"
#include "yaniko/runtime.h"

#include <windows.h>

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct PureVec {
    int32_t x;
    int32_t y;
} PureVec;

typedef struct PureDotArgs {
    PureVec v;
    int32_t bias;
} PureDotArgs;

typedef enum PureMode {
    PURE_MODE_FAST = 0,
    PURE_MODE_ACCURATE = 1
} PureMode;

#define PURE_TEX_TAG 0x505552455F544558ULL
#define PURE_FONT_TAG 0x505552455F464E54ULL

typedef struct PureTexNative {
    int32_t id;
    int* release_counter;
} PureTexNative;

static int g_pure_tex_releases = 0;

static void pure_tex_finalizer(void* ptr) {
    PureTexNative* t = (PureTexNative*)ptr;
    if (t != NULL) {
        if (t->release_counter != NULL) {
            ++(*t->release_counter);
        }
        free(t);
    }
}

static void pure_tex_alloc_native(YkSpace* space, void* args, void* ret) {
    int32_t id = 0;
    if (args != NULL) {
        memcpy(&id, args, sizeof(id));
    }
    PureTexNative* t = (PureTexNative*)malloc(sizeof(PureTexNative));
    t->id = id;
    t->release_counter = &g_pure_tex_releases;
    YkNativeHandle* h = yk_native_handle_new(space, PURE_TEX_TAG, t, pure_tex_finalizer);
    if (ret != NULL) {
        memcpy(ret, &h, sizeof(h));
    }
}

static void pure_tex_read_native(YkSpace* space, void* args, void* ret) {
    YkNativeHandle* h = NULL;
    if (args != NULL) {
        memcpy(&h, args, sizeof(h));
    }
    void* raw = NULL;
    const PureTexNative* t = (YK_NATIVE_HANDLE_GET(space, h, PURE_TEX_TAG, &raw) == YK_OK) ? (const PureTexNative*)raw : NULL;
    int32_t val = (t != NULL) ? t->id : -1;
    if (ret != NULL) {
        memcpy(ret, &val, sizeof(val));
    }
}

static void pure_tex_close_native(YkSpace* space, void* args, void* ret) {
    YkNativeHandle* h = NULL;
    if (args != NULL) {
        memcpy(&h, args, sizeof(h));
    }
    void* raw = NULL;
    PureTexNative* t = (YK_NATIVE_HANDLE_TAKE(space, h, PURE_TEX_TAG, &raw) == YK_OK) ? (PureTexNative*)raw : NULL;
    uint8_t closed = 0u;
    if (t != NULL) {
        pure_tex_finalizer(t);
        closed = 1u;
    }
    if (ret != NULL) {
        memcpy(ret, &closed, sizeof(closed));
    }
}

typedef struct PureHostClosureState {
    int32_t acc;
    int* cleanup_counter;
} PureHostClosureState;

static void pure_host_closure_fn(YkSpace* space, void* user_data, const void* const* captured_refs, uint32_t captured_ref_count, void* args, void* ret) {
    PureHostClosureState* st = (PureHostClosureState*)user_data;
    int32_t x = 0;
    if (args != NULL) {
        memcpy(&x, args, sizeof(x));
    }
    int32_t bonus = 0;
    if (captured_ref_count == 1u && captured_refs != NULL && captured_refs[0] != NULL) {
        (void)yk_bind_get_prop_i32(space, "pure_aot_mod.PureCycleNode", captured_refs[0], "tag", &bonus);
    }
    st->acc += 1;
    int32_t out = x + (st->acc * 10) + bonus;
    if (ret != NULL) {
        memcpy(ret, &out, sizeof(out));
    }
}

static void pure_host_closure_cleanup(void* user_data) {
    PureHostClosureState* st = (PureHostClosureState*)user_data;
    if (st != NULL) {
        if (st->cleanup_counter != NULL) {
            ++(*st->cleanup_counter);
        }
        free(st);
    }
}

static void pure_dot_native(YkSpace* space, void* args, void* ret) {
    (void)space;
    PureDotArgs a = {{0, 0}, 0};
    if (args != NULL) {
        memcpy(&a, args, sizeof(a));
    }
    int32_t res = a.v.x + a.v.y + a.bias;
    if (ret != NULL) {
        memcpy(ret, &res, sizeof(res));
    }
}

static int bind_pure_aot_contracts(YkSpace* space, int32_t boot_score) {
    /* 使用栈上临时缓冲构造并立即擦除，验证 yk_space_bind_type / yk_space_bind_native / yk_space_provide_* 内部深拷贝 */
    char qname_buf[32];
    char box_qname_buf[32];
    char fx_buf[8];
    char int_buf[8];
    char nat_name_buf[16];
    char vec_val_name_buf[24];
    char box_val_name_buf[24];
    char label_str_buf[16];
    memcpy(qname_buf, "pure_aot_mod.PureVec", sizeof("pure_aot_mod.PureVec"));
    memcpy(box_qname_buf, "pure_aot_mod.PureBox", sizeof("pure_aot_mod.PureBox"));
    memcpy(fx_buf, "x", 2u);
    memcpy(int_buf, "Int", 4u);
    memcpy(nat_name_buf, "pure.dot", sizeof("pure.dot"));
    memcpy(vec_val_name_buf, "pure.init_vec", sizeof("pure.init_vec"));
    memcpy(box_val_name_buf, "pure.boot_box", sizeof("pure.boot_box"));
    memcpy(label_str_buf, "PureC11Boot", sizeof("PureC11Boot"));

    YK_DEFINE_STRUCT(vec_spec, PureVec, qname_buf, YK_FIELD_NAMED(PureVec, int32_t, x, fx_buf, int_buf), YK_FIELD(PureVec, y, int_buf));
    if (yk_space_bind_type(space, &vec_spec) != YK_OK) {
        return 0;
    }

    YK_DEFINE_PAYLOADLESS_ENUM(mode_spec, PureMode, "pure_aot_mod.PureMode", YK_ENUM_VARIANT0("Fast", PURE_MODE_FAST), YK_ENUM_VARIANT0("Accurate", PURE_MODE_ACCURATE));
    if (yk_space_bind_type(space, &mode_spec) != YK_OK) {
        return 0;
    }

    YK_DEFINE_CLASS(box_spec, box_qname_buf, YK_CTORS(YK_CTOR(YK_SIG_STRING, YK_SIG_INT)), YK_PROPS(YK_PROP_RO("label", YK_SIG_STRING), YK_PROP_RW("score", YK_SIG_INT), YK_PROP_RO("readOnlyDouble", YK_SIG_INT)),
                    YK_METHODS(YK_METHOD("boost", YK_SIG_INT, YK_SIG_INT)));
    if (yk_space_bind_type(space, &box_spec) != YK_OK) {
        return 0;
    }

    if (YK_BIND_NATIVE_FN(space, nat_name_buf, pure_dot_native, int_buf, qname_buf, int_buf) != YK_OK) {
        return 0;
    }

    if (YK_BIND_NATIVE_FN(space, "pure.tex_alloc", pure_tex_alloc_native, YK_SIG_NATIVE_HANDLE, YK_SIG_INT) != YK_OK || YK_BIND_NATIVE_FN(space, "pure.tex_read", pure_tex_read_native, YK_SIG_INT, YK_SIG_NATIVE_HANDLE) != YK_OK ||
        YK_BIND_NATIVE_FN(space, "pure.tex_close", pure_tex_close_native, YK_SIG_BOOL, YK_SIG_NATIVE_HANDLE) != YK_OK) {
        return 0;
    }

    PureVec init_vec = {3, 4};
    if (YK_PROVIDE_VAL(space, vec_val_name_buf, qname_buf, init_vec) != YK_OK) {
        return 0;
    }

    int32_t local_score = boot_score;
    if (YK_PROVIDE_CONSTRUCT(space, box_val_name_buf, box_qname_buf, YK_ARG_CSTR(label_str_buf), YK_ARG_VAL(int_buf, local_score)) != YK_OK) {
        return 0;
    }

    memset(&init_vec, 0xCC, sizeof(init_vec));
    memset(&local_score, 0xCC, sizeof(local_score));
    memset(qname_buf, 'X', sizeof(qname_buf));
    memset(box_qname_buf, 'X', sizeof(box_qname_buf));
    memset(fx_buf, 'X', sizeof(fx_buf));
    memset(int_buf, 'X', sizeof(int_buf));
    memset(nat_name_buf, 'X', sizeof(nat_name_buf));
    memset(vec_val_name_buf, 'X', sizeof(vec_val_name_buf));
    memset(box_val_name_buf, 'X', sizeof(box_val_name_buf));
    memset(label_str_buf, 'X', sizeof(label_str_buf));
    return 1;
}

static int verify_pure_c11_host_ops(YkSpace* space) {
    /* 纯 C11 构造 public class、读写公开属性、拦截只读属性并调用实例方法 */
    YkString* lbl_in = yk_string_from_cstr(space, "HostBox");
    if (lbl_in == NULL) {
        return 0;
    }
    yk_root_add(space, lbl_in);
    struct {
        YkString* label;
        int32_t score;
    } box_ctor_args = {lbl_in, 30};
    void* box_obj = NULL;
    if (YK_CONSTRUCT(space, "pure_aot_mod.PureBox", &box_ctor_args, &box_obj, YK_SIG_STRING, YK_SIG_INT) != YK_OK || box_obj == NULL) {
        yk_root_remove(space, lbl_in);
        return 0;
    }
    yk_root_remove(space, lbl_in);
    yk_root_add(space, box_obj);

    YkString* got_lbl = NULL;
    int32_t got_score = 0;
    int32_t got_dbl = 0;
    if (yk_bind_get_prop_str(space, "pure_aot_mod.PureBox", box_obj, "label", &got_lbl) != YK_OK || got_lbl == NULL || strcmp(yk_string_data(got_lbl), "HostBox") != 0 ||
        yk_bind_get_prop_i32(space, "pure_aot_mod.PureBox", box_obj, "score", &got_score) != YK_OK || got_score != 31 || yk_bind_get_prop_i32(space, "pure_aot_mod.PureBox", box_obj, "readOnlyDouble", &got_dbl) != YK_OK || got_dbl != 62) {
        yk_root_remove(space, box_obj);
        return 0;
    }

    if (yk_bind_set_prop_i32(space, "pure_aot_mod.PureBox", box_obj, "score", 50) != YK_OK || yk_bind_set_prop_i32(space, "pure_aot_mod.PureBox", box_obj, "readOnlyDouble", 50) != YK_ERR_DENIED ||
        yk_bind_set_prop_cstr(space, "pure_aot_mod.PureBox", box_obj, "label", "Deny") != YK_ERR_DENIED) {
        yk_root_remove(space, box_obj);
        return 0;
    }

    int32_t delta = 12;
    int32_t boosted = 0;
    if (YK_CALL_METHOD(space, "pure_aot_mod.PureBox", box_obj, "boost", YK_SIG_INT, &delta, &boosted, YK_SIG_INT) != YK_OK || boosted != 62) {
        yk_root_remove(space, box_obj);
        return 0;
    }
    yk_root_remove(space, box_obj);

    /* 纯 C11 构造 public struct、原地修改属性与 mutating 方法回写 */
    PureVec vec_buf = {0, 0};
    int32_t vec_ctor_args[2] = {5, 8};
    if (YK_CONSTRUCT(space, "pure_aot_mod.PureVec", vec_ctor_args, &vec_buf, YK_SIG_INT, YK_SIG_INT) != YK_OK || vec_buf.x != 5 || vec_buf.y != 8) {
        return 0;
    }
    if (yk_bind_set_prop_i32(space, "pure_aot_mod.PureVec", &vec_buf, "x", 15) != YK_OK || vec_buf.x != 15 || vec_buf.y != 8) {
        return 0;
    }
    int32_t move_args[2] = {5, 2};
    int32_t sum_xy = 0;
    if (YK_CALL_METHOD(space, "pure_aot_mod.PureVec", &vec_buf, "translate", YK_SIG_INT, move_args, &sum_xy, YK_SIG_INT, YK_SIG_INT) != YK_OK || sum_xy != 30 || vec_buf.x != 20 || vec_buf.y != 10) {
        return 0;
    }

    /* 纯 C11 验证（仅链接 ykrt_core，external_enabled == 0）：NativeHandle 唯一释放权与标签核验 */
    if (yk_space_get_external_enabled(space) != 0) {
        return 0;
    }
    g_pure_tex_releases = 0;
    int32_t tex_id = 7;
    int32_t used_val = 0;
    if (YK_CALL_FUNC(space, "pure_aot_mod", "usePureTextureOnce", YK_SIG_INT, &tex_id, &used_val, YK_SIG_INT) != YK_OK || used_val != 70 || g_pure_tex_releases != 1) {
        return 0;
    }
    yk_gc_collect(space);
    if (g_pure_tex_releases != 1) {
        return 0;
    }
    int32_t dropped_val = 0;
    int32_t tex_id2 = 9;
    if (YK_CALL_FUNC(space, "pure_aot_mod", "dropUnclosedPureTexture", YK_SIG_INT, &tex_id2, &dropped_val, YK_SIG_INT) != YK_OK || dropped_val != 9) {
        return 0;
    }
    yk_gc_collect(space);
    if (g_pure_tex_releases != 2) {
        return 0;
    }
    int dummy_font = 123;
    YkNativeHandle* font_h = yk_native_handle_new(space, PURE_FONT_TAG, &dummy_font, NULL);
    uint64_t font_tag = 0u;
    void* nh_ptr = NULL;
    if (font_h == NULL || yk_native_handle_tag(space, font_h, &font_tag) != YK_OK || font_tag != PURE_FONT_TAG) {
        return 0;
    }
    if (yk_native_handle_get(space, font_h, PURE_TEX_TAG, &nh_ptr) != YK_ERR_INVALID_ARG || nh_ptr != NULL || yk_native_handle_take(space, font_h, PURE_TEX_TAG, &nh_ptr) != YK_ERR_INVALID_ARG || nh_ptr != NULL) {
        return 0;
    }
    if (yk_native_handle_get(space, font_h, PURE_FONT_TAG, &nh_ptr) != YK_OK || nh_ptr != &dummy_font || yk_native_handle_take(space, font_h, PURE_FONT_TAG, &nh_ptr) != YK_OK || nh_ptr != &dummy_font ||
        yk_native_handle_get(space, font_h, PURE_FONT_TAG, &nh_ptr) != YK_OK || nh_ptr != NULL) {
        return 0;
    }

    /* 纯 C11 验证：纯值 Array<UByte> 与 Array<PureVec> 零拷贝读写 + 非纯值类型拒绝 */
    const uint8_t raw_bytes[4] = {10u, 20u, 30u, 40u};
    YkArray* byte_arr = yk_byte_array_new(space, raw_bytes, 4);
    if (byte_arr == NULL || yk_array_len(byte_arr) != 4) {
        return 0;
    }
    yk_root_add(space, byte_arr);
    int32_t byte_sum = 0;
    if (YK_CALL_FUNC(space, "pure_aot_mod", "sumAndMutateBytes", YK_SIG_INT, &byte_arr, &byte_sum, YK_SIG_ARRAY(YK_SIG_UBYTE)) != YK_OK || byte_sum != 4100) {
        yk_root_remove(space, byte_arr);
        return 0;
    }
    size_t ro_len = 0u;
    const uint8_t* ro_ptr = (const uint8_t*)yk_array_data_ro(space, byte_arr, "UByte", &ro_len);
    if (ro_ptr == NULL || ro_len != 4u || ro_ptr[0] != 15u || yk_array_data_ro(space, byte_arr, "Int", NULL) != NULL) {
        yk_root_remove(space, byte_arr);
        return 0;
    }
    uint8_t* mut_ptr = (uint8_t*)yk_array_data_mut(space, byte_arr, "UByte", NULL);
    if (mut_ptr == NULL) {
        yk_root_remove(space, byte_arr);
        return 0;
    }
    mut_ptr[3] = 99u;
    if (YK_CALL_FUNC(space, "pure_aot_mod", "sumAndMutateBytes", YK_SIG_INT, &byte_arr, &byte_sum, YK_SIG_ARRAY(YK_SIG_UBYTE)) != YK_OK || byte_sum != (4000 + 15 + 20 + 30 + 99)) {
        yk_root_remove(space, byte_arr);
        return 0;
    }
    yk_root_remove(space, byte_arr);

    PureVec init_vecs[2] = {{1, 2}, {3, 4}};
    YkArray* vec_arr = NULL;
    if (YK_ARRAY_NEW_VALUES(space, "pure_aot_mod.PureVec", 2, init_vecs, &vec_arr) != YK_OK || vec_arr == NULL || yk_array_len(vec_arr) != 2) {
        return 0;
    }
    yk_root_add(space, vec_arr);
    int32_t vec_total = 0;
    if (YK_CALL_FUNC(space, "pure_aot_mod", "sumPureVecArray", YK_SIG_INT, &vec_arr, &vec_total, YK_SIG_ARRAY("pure_aot_mod.PureVec")) != YK_OK || vec_total != 210) {
        yk_root_remove(space, vec_arr);
        return 0;
    }
    size_t vec_count = 0u;
    const PureVec* vec_ro = YK_ARRAY_DATA_RO(PureVec, space, vec_arr, "pure_aot_mod.PureVec", &vec_count);
    if (vec_ro == NULL || vec_count != 2u || vec_ro[1].x != 13 || vec_ro[1].y != 24) {
        yk_root_remove(space, vec_arr);
        return 0;
    }
    yk_root_remove(space, vec_arr);

    /* 纯 C11 验证含嵌套 GC 引用复合值 YkValueRoot 跨压力 GC 保活与无载荷 enum 传参 */
    {
        YkString* comp_tag = yk_string_from_cstr(space, "Pure");
        yk_root_add(space, comp_tag);
        struct {
            YkString* tag;
            int32_t score;
        } make_comp_args = {comp_tag, 19};
        uint8_t comp_buf[64] = {0};
        if (YK_CALL_FUNC(space, "pure_aot_mod", "makePureComposite", "pure_aot_mod.PureComposite", &make_comp_args, comp_buf, YK_SIG_STRING, YK_SIG_INT) != YK_OK) {
            yk_root_remove(space, comp_tag);
            return 0;
        }
        yk_root_remove(space, comp_tag);
        YkValueRoot* comp_root = NULL;
        if (yk_value_root_create(space, "pure_aot_mod.PureComposite", comp_buf, &comp_root) != YK_OK || comp_root == NULL) {
            return 0;
        }
        memset(comp_buf, 0, sizeof(comp_buf));
        int prev_stress = yk_space_get_gc_stress(space);
        yk_space_set_gc_stress(space, 1);
        for (int r = 0; r < 4; ++r) {
            (void)yk_string_from_cstr(space, "pure_aot_gc_churn");
            yk_gc_collect(space);
        }
        yk_space_set_gc_stress(space, prev_stress);
        struct {
            void* tag_ptr;
            void* box_ptr;
            PureMode mode;
        } eval_comp_args;
        memcpy(&eval_comp_args, yk_value_root_get(comp_root), sizeof(void*) * 2u);
        eval_comp_args.mode = PURE_MODE_ACCURATE;
        int32_t comp_res = 0;
        YkStatus eval_st = YK_CALL_FUNC(space, "pure_aot_mod", "evalPureComposite", YK_SIG_INT, &eval_comp_args, &comp_res, "pure_aot_mod.PureComposite", "pure_aot_mod.PureMode");
        yk_value_root_destroy(comp_root);
        if (eval_st != YK_OK || comp_res != (4 * 100 + 20 * 10)) {
            return 0;
        }
    }

    YkArray* rejected_arr = NULL;
    if (yk_array_new_values(space, "String", 2, NULL, &rejected_arr) != YK_ERR_DENIED || yk_array_new_values(space, "AnyRef", 2, NULL, &rejected_arr) != YK_ERR_DENIED ||
        yk_array_new_values(space, "NativeHandle", 2, NULL, &rejected_arr) != YK_ERR_DENIED) {
        return 0;
    }

    /* 纯 C11 验证：yk_closure_from_host 有状态调用 + 双向引用环零显式根全回收 */
    int host_cleanups = 0;
    PureHostClosureState* st1 = (PureHostClosureState*)calloc(1u, sizeof(PureHostClosureState));
    st1->acc = 0;
    st1->cleanup_counter = &host_cleanups;
    YkClosure* host_clo = NULL;
    if (YK_HOST_CLOSURE(space, pure_host_closure_fn, st1, pure_host_closure_cleanup, 0u, NULL, &host_clo, YK_SIG_INT, YK_SIG_INT) != YK_OK || host_clo == NULL) {
        free(st1);
        return 0;
    }
    yk_root_add(space, host_clo);
    struct {
        YkClosure* fn;
        int32_t base;
    } invoke_args = {host_clo, 5};
    int32_t invoke_res = 0;
    if (YK_CALL_FUNC(space, "pure_aot_mod", "invokeHostClosureTwice", YK_SIG_INT, &invoke_args, &invoke_res, YK_SIG_FN(YK_SIG_INT, YK_SIG_INT), YK_SIG_INT) != YK_OK || invoke_res != ((5 + 10) + (6 + 20))) {
        yk_root_remove(space, host_clo);
        return 0;
    }
    int32_t direct_arg = 100;
    int32_t direct_ret = 0;
    if (YK_CLOSURE_CALL(space, host_clo, YK_SIG_INT, &direct_arg, &direct_ret, YK_SIG_INT) != YK_OK || direct_ret != 130) {
        yk_root_remove(space, host_clo);
        return 0;
    }
    yk_root_remove(space, host_clo);
    yk_gc_collect(space);
    if (host_cleanups != 1) {
        return 0;
    }

    /* 双向引用环：PureCycleNode.cb -> host_closure 且 host_closure.captured_refs[0] -> PureCycleNode */
    struct {
        int32_t tag;
        YkClosure* cb;
    } node_ctor_args = {500, NULL};
    void* cycle_node = NULL;
    if (YK_CONSTRUCT(space, "pure_aot_mod.PureCycleNode", &node_ctor_args, &cycle_node, YK_SIG_INT, YK_SIG_NULLABLE_FN(YK_SIG_INT, YK_SIG_INT)) != YK_OK || cycle_node == NULL) {
        return 0;
    }
    yk_root_add(space, cycle_node);
    PureHostClosureState* st_cyc = (PureHostClosureState*)calloc(1u, sizeof(PureHostClosureState));
    st_cyc->acc = 0;
    st_cyc->cleanup_counter = &host_cleanups;
    void* cap_refs[1] = {cycle_node};
    YkClosure* cyc_clo = NULL;
    if (YK_HOST_CLOSURE(space, pure_host_closure_fn, st_cyc, pure_host_closure_cleanup, 1u, cap_refs, &cyc_clo, YK_SIG_INT, YK_SIG_INT) != YK_OK || cyc_clo == NULL) {
        free(st_cyc);
        yk_root_remove(space, cycle_node);
        return 0;
    }
    if (yk_bind_set_prop(space, "pure_aot_mod.PureCycleNode", cycle_node, "cb", YK_SIG_NULLABLE_FN(YK_SIG_INT, YK_SIG_INT), &cyc_clo) != YK_OK) {
        yk_root_remove(space, cycle_node);
        return 0;
    }
    cyc_clo = NULL;
    yk_gc_collect(space);
    if (host_cleanups != 1) {
        yk_root_remove(space, cycle_node);
        return 0;
    }
    struct {
        void* node;
        int32_t x;
    } trig_args = {cycle_node, 3};
    int32_t trig_out = 0;
    if (YK_CALL_FUNC(space, "pure_aot_mod", "triggerCycleNode", YK_SIG_INT, &trig_args, &trig_out, "pure_aot_mod.PureCycleNode", YK_SIG_INT) != YK_OK || trig_out != (3 + 10 + 500)) {
        yk_root_remove(space, cycle_node);
        return 0;
    }
    /* 移除外部唯一强根后，PureCycleNode <-> YkClosure 引用环必须被标记-清除 GC 100% 回收 */
    yk_root_remove(space, cycle_node);
    cycle_node = NULL;
    yk_gc_collect(space);
    if (host_cleanups != 2) {
        return 0;
    }

    /* 纯 C11 验证：线程固定自省与解绑 */
    if (yk_space_get_pinned_thread_id(space) != 0u || yk_space_pin_current_thread(space) != YK_OK || yk_space_get_pinned_thread_id(space) != (uint32_t)GetCurrentThreadId() || yk_space_unpin_thread(space) != YK_OK ||
        yk_space_get_pinned_thread_id(space) != 0u) {
        return 0;
    }
    return 1;
}

static int read_file_bytes(const char* path_utf8, uint8_t** out_data, size_t* out_size) {
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path_utf8, -1, NULL, 0);
    if (wlen <= 0) {
        return 0;
    }
    wchar_t* wpath = (wchar_t*)malloc((size_t)wlen * sizeof(wchar_t));
    if (wpath == NULL) {
        return 0;
    }
    MultiByteToWideChar(CP_UTF8, 0, path_utf8, -1, wpath, wlen);
    FILE* fp = NULL;
    if (_wfopen_s(&fp, wpath, L"rb") != 0 || fp == NULL) {
        free(wpath);
        return 0;
    }
    free(wpath);
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return 0;
    }
    long len = ftell(fp);
    if (len <= 0 || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return 0;
    }
    size_t sz = (size_t)len;
    uint8_t* buf = (uint8_t*)malloc(sz);
    if (buf == NULL) {
        fclose(fp);
        return 0;
    }
    size_t nread = fread(buf, 1u, sz, fp);
    fclose(fp);
    if (nread != sz) {
        free(buf);
        return 0;
    }
    *out_data = buf;
    *out_size = sz;
    return 1;
}

static int verify_two_spaces_isolation(int use_memory_bytes, const char* ykn_path, const uint8_t* ykn_bytes, size_t ykn_size, const uint8_t* std_bytes, size_t std_size) {
    YkSpace* s1 = yk_space_create();
    YkSpace* s2 = yk_space_create();
    if (s1 == NULL || s2 == NULL) {
        fprintf(stderr, "failed to create spaces\n");
        yk_space_destroy(s1);
        yk_space_destroy(s2);
        return 0;
    }

    yk_space_register_std_natives(s1);
    yk_space_register_std_natives(s2);
    if (!bind_pure_aot_contracts(s1, 100) || !bind_pure_aot_contracts(s2, 200)) {
        fprintf(stderr, "failed to bind pure_aot_mod contracts\n");
        yk_space_destroy(s1);
        yk_space_destroy(s2);
        return 0;
    }

    YkStatus std_st1 = use_memory_bytes ? yk_space_load_module(s1, std_bytes, std_size, NULL, 0u) : yk_space_load_module_file(s1, YK_STD_YKN_PATH, NULL, 0u);
    YkStatus std_st2 = use_memory_bytes ? yk_space_load_module(s2, std_bytes, std_size, NULL, 0u) : yk_space_load_module_file(s2, YK_STD_YKN_PATH, NULL, 0u);
    if (std_st1 != YK_OK || std_st2 != YK_OK) {
        fprintf(stderr, "failed to preload std (%s): st1=%d(%s) st2=%d(%s)\n", use_memory_bytes ? "memory" : "file", (int)std_st1, yk_space_last_error(s1), (int)std_st2, yk_space_last_error(s2));
        yk_space_destroy(s1);
        yk_space_destroy(s2);
        return 0;
    }

    char name1[128] = {0};
    YkStatus st1 = use_memory_bytes ? yk_space_load_module(s1, ykn_bytes, ykn_size, name1, sizeof(name1)) : yk_space_load_module_file(s1, ykn_path, name1, sizeof(name1));
    /* out_module_name 允许传 NULL */
    YkStatus st2 = use_memory_bytes ? yk_space_load_module(s2, ykn_bytes, ykn_size, NULL, 0u) : yk_space_load_module_file(s2, ykn_path, NULL, 0u);
    if (st1 != YK_OK || st2 != YK_OK || strcmp(name1, "pure_aot_mod") != 0) {
        fprintf(stderr, "failed to load pure_aot_mod (%s): st1=%d(%s) st2=%d(%s) name='%s'\n", use_memory_bytes ? "memory" : "file", (int)st1, yk_space_last_error(s1), (int)st2, yk_space_last_error(s2), name1);
        yk_space_destroy(s1);
        yk_space_destroy(s2);
        return 0;
    }

    int32_t r1a = 0;
    int32_t r1b = 0;
    int32_t r2a = 0;
    if (yk_space_call_main(s1, "pure_aot_mod", &r1a) != YK_OK || yk_space_call_main(s1, "pure_aot_mod", &r1b) != YK_OK || yk_space_call_main(s2, "pure_aot_mod", &r2a) != YK_OK) {
        fprintf(stderr, "call_main failed (%s)\n", use_memory_bytes ? "memory" : "file");
        yk_space_destroy(s1);
        yk_space_destroy(s2);
        return 0;
    }

    /* s1 调用两次后 counter=20；s2 初次调用仍从 10 起步得 15，两者完全隔离 */
    if (r1a != 15 || r1b != 20 || r2a != 15) {
        fprintf(stderr, "space isolation mismatch (%s): r1a=%d r1b=%d r2a=%d\n", use_memory_bytes ? "memory" : "file", r1a, r1b, r2a);
        yk_space_destroy(s1);
        yk_space_destroy(s2);
        return 0;
    }

    int32_t snap1 = 0;
    int32_t snap2 = 0;
    if (YK_CALL_FUNC0(s1, "pure_aot_mod", "readBootSnapshot", YK_SIG_INT, &snap1) != YK_OK || YK_CALL_FUNC0(s2, "pure_aot_mod", "readBootSnapshot", YK_SIG_INT, &snap2) != YK_OK || snap1 != 108 || snap2 != 208) {
        fprintf(stderr, "@Native val deferred construct isolation mismatch (%s): snap1=%d snap2=%d\n", use_memory_bytes ? "memory" : "file", snap1, snap2);
        yk_space_destroy(s1);
        yk_space_destroy(s2);
        return 0;
    }
    {
        YkFuncHandle* fh = NULL;
        int32_t fh_snap = 0;
        if (YK_RESOLVE_FUNC0(s1, "pure_aot_mod", "readBootSnapshot", YK_SIG_INT, &fh) != YK_OK || fh == NULL || yk_func_handle_call(s1, fh, NULL, &fh_snap) != YK_OK || fh_snap != 108 ||
            yk_func_handle_call(s2, fh, NULL, &fh_snap) != YK_ERR_INVALID_ARG || yk_func_handle_release(s2, fh) != YK_ERR_INVALID_ARG || yk_func_handle_release(s1, fh) != YK_OK) {
            fprintf(stderr, "pure AOT YkFuncHandle lifecycle/cross-space check failed\n");
            yk_space_destroy(s1);
            yk_space_destroy(s2);
            return 0;
        }
    }

    if (!verify_pure_c11_host_ops(s1)) {
        fprintf(stderr, "pure C11 construct/prop/method verification failed (%s): %s\n", use_memory_bytes ? "memory" : "file", yk_space_last_error(s1));
        yk_space_destroy(s1);
        yk_space_destroy(s2);
        return 0;
    }

    /* 纯 C11 跨空间纯值拷贝与类引用拒绝验证 */
    {
        PureVec v_src = {42, 99};
        PureVec v_dst = {0, 0};
        if (yk_space_copy_value(s1, s2, "pure_aot_mod.PureVec", &v_src, &v_dst) != YK_OK || v_dst.x != 42 || v_dst.y != 99) {
            fprintf(stderr, "pure C11 cross-space struct copy failed: %s\n", yk_space_last_error(s2));
            yk_space_destroy(s1);
            yk_space_destroy(s2);
            return 0;
        }
        YkString* str_src = yk_string_from_cstr(s1, "CrossSpacePureC11");
        yk_root_add(s1, str_src);
        YkString* str_dst = NULL;
        if (yk_space_copy_value(s1, s2, "String", &str_src, &str_dst) != YK_OK || str_dst == NULL || str_dst == str_src || strcmp(yk_string_data(str_dst), "CrossSpacePureC11") != 0) {
            yk_root_remove(s1, str_src);
            yk_space_destroy(s1);
            yk_space_destroy(s2);
            return 0;
        }
        yk_root_remove(s1, str_src);
        void* fake_cls = NULL;
        void* out_cls = NULL;
        if (yk_space_copy_value(s1, s2, "pure_aot_mod.PureBox?", &fake_cls, &out_cls) != YK_ERR_DENIED || yk_space_copy_value(s1, s2, "NativeHandle?", &fake_cls, &out_cls) != YK_ERR_DENIED) {
            yk_space_destroy(s1);
            yk_space_destroy(s2);
            return 0;
        }
    }

    yk_space_destroy(s1);
    yk_space_destroy(s2);
    return 1;
}

/* 仅链接 ykrt_core（不含 ykrt_vm），验证 .ykn 双路径装载、多空间隔离、卸载回收与未装 VM 时的 .ykb 报错 */
int main(void) {
    uint8_t* ykn_bytes = NULL;
    size_t ykn_size = 0u;
    if (!read_file_bytes(YK_PURE_AOT_YKN_PATH, &ykn_bytes, &ykn_size)) {
        fprintf(stderr, "failed to read %s\n", YK_PURE_AOT_YKN_PATH);
        return 1;
    }
    uint8_t* std_bytes = NULL;
    size_t std_size = 0u;
    if (!read_file_bytes(YK_STD_YKN_PATH, &std_bytes, &std_size)) {
        fprintf(stderr, "failed to read %s\n", YK_STD_YKN_PATH);
        free(ykn_bytes);
        return 1;
    }

    /* 1. 文件路径多空间装载与隔离 */
    if (!verify_two_spaces_isolation(0, YK_PURE_AOT_YKN_PATH, ykn_bytes, ykn_size, std_bytes, std_size)) {
        free(std_bytes);
        free(ykn_bytes);
        return 1;
    }

    /* 2. 内存字节路径多空间装载、立即释放调用方缓冲与隔离 */
    uint8_t* temp_copy = (uint8_t*)malloc(ykn_size);
    if (temp_copy == NULL) {
        free(std_bytes);
        free(ykn_bytes);
        return 1;
    }
    memcpy(temp_copy, ykn_bytes, ykn_size);
    YkSpace* mem_s1 = yk_space_create();
    YkSpace* mem_s2 = yk_space_create();
    yk_space_register_std_natives(mem_s1);
    yk_space_register_std_natives(mem_s2);
    if (!bind_pure_aot_contracts(mem_s1, 100) || !bind_pure_aot_contracts(mem_s2, 200)) {
        fprintf(stderr, "failed to bind contracts on memory spaces\n");
        free(temp_copy);
        free(std_bytes);
        free(ykn_bytes);
        yk_space_destroy(mem_s1);
        yk_space_destroy(mem_s2);
        return 1;
    }
    if (yk_space_load_module(mem_s1, std_bytes, std_size, NULL, 0u) != YK_OK || yk_space_load_module(mem_s2, std_bytes, std_size, NULL, 0u) != YK_OK || yk_space_load_module(mem_s1, temp_copy, ykn_size, NULL, 0u) != YK_OK ||
        yk_space_load_module(mem_s2, temp_copy, ykn_size, NULL, 0u) != YK_OK) {
        fprintf(stderr, "memory load failed: %s\n", yk_space_last_error(mem_s1));
        free(temp_copy);
        free(std_bytes);
        free(ykn_bytes);
        yk_space_destroy(mem_s1);
        yk_space_destroy(mem_s2);
        return 1;
    }
    /* 返回后调用方立即覆写并释放源缓冲区 */
    memset(temp_copy, 0xCC, ykn_size);
    free(temp_copy);

    int32_t m1 = 0;
    int32_t m2 = 0;
    if (yk_space_call_main(mem_s1, "pure_aot_mod", &m1) != YK_OK || yk_space_call_main(mem_s2, "pure_aot_mod", &m2) != YK_OK || m1 != 15 || m2 != 15) {
        fprintf(stderr, "post-free memory image execution failed: m1=%d m2=%d\n", m1, m2);
        free(std_bytes);
        free(ykn_bytes);
        yk_space_destroy(mem_s1);
        yk_space_destroy(mem_s2);
        return 1;
    }
    yk_space_destroy(mem_s1);
    yk_space_destroy(mem_s2);

    /* 3. 验证纯 AOT 宿主未安装 VM 时传入 .ykb 魔数返回 YK_ERR_BAD_BYTECODE */
    YkSpace* vm_check = yk_space_create();
    const uint8_t fake_ykb[8] = {0x0Du, 0x00u, 0x07u, 0x21u, 0x00u, 0x00u, 0x00u, 0x00u};
    YkStatus ykb_st = yk_space_load_module(vm_check, fake_ykb, sizeof(fake_ykb), NULL, 0u);
    if (ykb_st != YK_ERR_BAD_BYTECODE || strstr(yk_space_last_error(vm_check), "VM") == NULL) {
        fprintf(stderr, "expected YK_ERR_BAD_BYTECODE without VM, got %d (%s)\n", (int)ykb_st, yk_space_last_error(vm_check));
        yk_space_destroy(vm_check);
        free(std_bytes);
        free(ykn_bytes);
        return 1;
    }
    yk_space_destroy(vm_check);

    /* 3.5 纯 C11 宿主契约失配装载期拒绝（字段偏移错位 / 未绑定值结构体） */
    {
        YkSpace* bad_sp = yk_space_create();
        yk_space_register_std_natives(bad_sp);
        if (yk_space_load_module(bad_sp, std_bytes, std_size, NULL, 0u) != YK_OK) {
            yk_space_destroy(bad_sp);
            free(std_bytes);
            free(ykn_bytes);
            return 1;
        }
        const char* params[2] = {"pure_aot_mod.PureVec", "Int"};
        YkHostFuncSig fn_sig = {0u, 2u, params, "Int"};
        /* 故意漏调用 yk_space_bind_type，装载必须被拒绝并返回 YK_ERR_BAD_MODULE */
        if (yk_space_bind_native(bad_sp, "pure.dot", pure_dot_native, &fn_sig) != YK_OK || yk_space_load_module(bad_sp, ykn_bytes, ykn_size, NULL, 0u) != YK_ERR_BAD_MODULE) {
            fprintf(stderr, "expected YK_ERR_BAD_MODULE when value struct YkHostTypeSpec is missing (%s)\n", yk_space_last_error(bad_sp));
            yk_space_destroy(bad_sp);
            free(std_bytes);
            free(ykn_bytes);
            return 1;
        }
        /* 注册错误字段偏移，装载同样必须被拒绝并返回 YK_ERR_BAD_MODULE */
        YkHostFieldSpec bad_fields[2] = {
            {"x", "Int", 0u, 4u, 4u},
            {"y", "Int", 8u, 4u, 4u},
        };
        YkHostTypeSpec bad_vec = {"pure_aot_mod.PureVec", YK_HOST_TYPE_STRUCT, YK_HOST_BIND_RAW_LAYOUT, 12u, 4u, 2u, bad_fields, 0u, NULL, 0u, NULL, 0u, NULL, 0u, NULL};
        if (yk_space_bind_type(bad_sp, &bad_vec) != YK_OK || yk_space_load_module(bad_sp, ykn_bytes, ykn_size, NULL, 0u) != YK_ERR_BAD_MODULE) {
            fprintf(stderr, "expected YK_ERR_BAD_MODULE on mismatched C11 struct layout (%s)\n", yk_space_last_error(bad_sp));
            yk_space_destroy(bad_sp);
            free(std_bytes);
            free(ykn_bytes);
            return 1;
        }
        yk_space_destroy(bad_sp);
    }

    /* 4. 验证全部关联空间销毁后，文件装载的 .ykn 已通过 FreeLibrary 干净卸载（临时文件可被立即删除） */
    wchar_t tmp_dir[MAX_PATH];
    wchar_t tmp_file[MAX_PATH];
    if (GetTempPathW(MAX_PATH, tmp_dir) > 0u && GetTempFileNameW(tmp_dir, L"ykn", 0u, tmp_file) != 0u) {
        FILE* fp = NULL;
        if (_wfopen_s(&fp, tmp_file, L"wb") == 0 && fp != NULL) {
            fwrite(ykn_bytes, 1u, ykn_size, fp);
            fclose(fp);
            char tmp_utf8[1024] = {0};
            WideCharToMultiByte(CP_UTF8, 0, tmp_file, -1, tmp_utf8, (int)sizeof(tmp_utf8), NULL, NULL);
            if (!verify_two_spaces_isolation(0, tmp_utf8, ykn_bytes, ykn_size, std_bytes, std_size)) {
                DeleteFileW(tmp_file);
                free(std_bytes);
                free(ykn_bytes);
                return 1;
            }
            if (!DeleteFileW(tmp_file)) {
                fprintf(stderr, "expected temp .ykn to be deletable after all spaces destroyed (FreeLibrary leak?)\n");
                free(std_bytes);
                free(ykn_bytes);
                return 1;
            }
        }
    }

    free(std_bytes);
    free(ykn_bytes);
    return run_coroutine_workflow(0, 0);
}
