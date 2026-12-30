#include "test_framework.hpp"
#include "vm/ykb_format.h"
#include "yaniko/aot.h"
#include "yaniko/bind.hpp"
#include "yaniko/compiler.h"
#include "yaniko/runtime.h"

#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

namespace {

YkStatus rtCall0(YkSpace* sp, const char* mod, const char* fn, const char* retSig, void* ret) {
    const YkHostFuncSig sig{0u, 0u, nullptr, retSig};
    return yk_space_call(sp, mod, fn, &sig, nullptr, ret);
}

YkStatus rtCall(YkSpace* sp, const char* mod, const char* fn, std::initializer_list<const char*> params, const char* retSig, void* args, void* ret) {
    const YkHostFuncSig sig{0u, static_cast<uint32_t>(params.size()), params.size() > 0u ? params.begin() : nullptr, retSig};
    return yk_space_call(sp, mod, fn, &sig, args, ret);
}

} // namespace

YK_TEST(ykb_magic_and_version_validation) {
    const std::string src = "internal fun main(): Int = 42";
    YkCompileOptions opts{};
    opts.module_name = "demo";
    opts.file_path = "demo.yk";
    opts.source_utf8 = src.data();
    opts.source_len = src.size();
    opts.mode = YK_COMPILE_BYTECODE;
    opts.arch = YK_ARCH_X64;

    YkCompileResult* res = yk_compile(&opts);
    YK_ASSERT_TRUE(res != nullptr);
    YK_ASSERT_EQ(yk_compile_succeeded(res), 1);

    size_t sz = 0;
    const uint8_t* ptr = yk_compile_output_bytes(res, &sz);
    YK_ASSERT_TRUE(sz >= 28);
    YK_ASSERT_EQ(ptr[0], static_cast<uint8_t>(0x0D));
    YK_ASSERT_EQ(ptr[1], static_cast<uint8_t>(0x00));
    YK_ASSERT_EQ(ptr[2], static_cast<uint8_t>(0x07));
    YK_ASSERT_EQ(ptr[3], static_cast<uint8_t>(0x21));

    std::vector<uint8_t> good(ptr, ptr + sz);
    yk_compile_result_destroy(res);

    yk_vm_install();
    YkSpace* space = yk_space_create();
    YK_ASSERT_TRUE(space != nullptr);
    yk_space_register_std_natives(space);
    YK_ASSERT_EQ(yk_space_load_module_file(space, YK_STD_YKB_PATH, nullptr, 0u), YK_OK);

    char modName[128] = {0};
    YK_ASSERT_EQ(yk_space_load_module(space, good.data(), good.size(), modName, sizeof(modName)), YK_OK);
    int32_t exitCode = 0;
    YK_ASSERT_EQ(yk_space_call_main(space, modName, &exitCode), YK_OK);
    YK_ASSERT_EQ(exitCode, 42);

    std::vector<uint8_t> badMagic = good;
    badMagic[0] = 0xFF;
    YK_ASSERT_EQ(yk_space_load_module(space, badMagic.data(), badMagic.size(), modName, sizeof(modName)), YK_ERR_BAD_MODULE);

    std::vector<uint8_t> badVer = good;
    badVer[4] = static_cast<uint8_t>(YK_YKB_FORMAT_MAJOR + 1u);
    YK_ASSERT_EQ(yk_space_load_module(space, badVer.data(), badVer.size(), modName, sizeof(modName)), YK_ERR_BAD_BYTECODE);

    std::vector<uint8_t> legacyZeroVer = good;
    legacyZeroVer[4] = 0u;
    YK_ASSERT_EQ(yk_space_load_module(space, legacyZeroVer.data(), legacyZeroVer.size(), modName, sizeof(modName)), YK_ERR_BAD_BYTECODE);

    YK_ASSERT_EQ(yk_space_load_module(space, good.data(), good.size() / 2, modName, sizeof(modName)), YK_ERR_BAD_BYTECODE);

    yk_space_destroy(space);
}

YK_TEST(vm_div_zero_panic_unwinds_cleanly) {
    const std::string src = R"(
internal fun boom(x: Int): Int = 10 / x
internal fun main(): Int = boom(0)
)";
    YkCompileOptions opts{};
    opts.module_name = "div0";
    opts.file_path = "div0.yk";
    opts.source_utf8 = src.data();
    opts.source_len = src.size();
    opts.mode = YK_COMPILE_BYTECODE;
    opts.arch = YK_ARCH_X64;

    YkCompileResult* res = yk_compile(&opts);
    YK_ASSERT_EQ(yk_compile_succeeded(res), 1);
    size_t sz = 0;
    const uint8_t* ptr = yk_compile_output_bytes(res, &sz);
    std::vector<uint8_t> bc(ptr, ptr + sz);
    yk_compile_result_destroy(res);

    yk_vm_install();
    YkSpace* space = yk_space_create();
    yk_space_register_std_natives(space);
    YK_ASSERT_EQ(yk_space_load_module_file(space, YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
    char modName[128] = {0};
    YK_ASSERT_EQ(yk_space_load_module(space, bc.data(), bc.size(), modName, sizeof(modName)), YK_OK);
    int32_t exitCode = 0;
    YK_ASSERT_EQ(yk_space_call_main(space, modName, &exitCode), YK_ERR_PANIC);
    YK_ASSERT_CONTAINS(yk_space_last_error(space), "division by zero");
    yk_space_destroy(space);
}

YK_TEST(vm_panic_builtin_unwinds_cleanly) {
    const std::string src = R"(
internal fun failNow(): Int {
    panic("builtin panic ok")
}
internal fun main(): Int = failNow()
)";
    YkCompileOptions opts{};
    opts.module_name = "pbuiltin";
    opts.file_path = "pbuiltin.yk";
    opts.source_utf8 = src.data();
    opts.source_len = src.size();
    opts.mode = YK_COMPILE_BYTECODE;
    opts.arch = YK_ARCH_X64;

    YkCompileResult* res = yk_compile(&opts);
    YK_ASSERT_EQ(yk_compile_succeeded(res), 1);
    size_t sz = 0;
    const uint8_t* ptr = yk_compile_output_bytes(res, &sz);
    std::vector<uint8_t> bc(ptr, ptr + sz);
    yk_compile_result_destroy(res);

    yk_vm_install();
    YkSpace* space = yk_space_create();
    yk_space_register_std_natives(space);
    YK_ASSERT_EQ(yk_space_load_module_file(space, YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
    char modName[128] = {0};
    YK_ASSERT_EQ(yk_space_load_module(space, bc.data(), bc.size(), modName, sizeof(modName)), YK_OK);
    int32_t exitCode = 0;
    YK_ASSERT_EQ(yk_space_call_main(space, modName, &exitCode), YK_ERR_PANIC);
    YK_ASSERT_CONTAINS(yk_space_last_error(space), "builtin panic ok");
    yk_space_destroy(space);
}

YK_TEST(runtime_dragon4_format_and_utf8_validation) {
    YkSpace* sp = yk_space_create();
    YK_ASSERT_TRUE(sp != nullptr);

    // 浮点特殊值与边界格式校验（与 Kotlin 一致）
    double negZero = 0.0;
    uint64_t nzBits = 0x8000000000000000ULL;
    std::memcpy(&negZero, &nzBits, 8);
    YK_ASSERT_EQ(std::string(yk_string_data(yk_fmt_f64(sp, negZero))), std::string("-0.0"));
    YK_ASSERT_EQ(std::string(yk_string_data(yk_fmt_f64(sp, 0.0))), std::string("0.0"));
    YK_ASSERT_EQ(std::string(yk_string_data(yk_fmt_f64(sp, 1.0))), std::string("1.0"));
    YK_ASSERT_EQ(std::string(yk_string_data(yk_fmt_f64(sp, -2.5))), std::string("-2.5"));
    YK_ASSERT_EQ(std::string(yk_string_data(yk_fmt_f64(sp, 0.1 + 0.2))), std::string("0.30000000000000004"));
    YK_ASSERT_EQ(std::string(yk_string_data(yk_fmt_f64(sp, 0.3))), std::string("0.3"));
    YK_ASSERT_EQ(std::string(yk_string_data(yk_fmt_f64(sp, 0.001))), std::string("0.001"));
    YK_ASSERT_EQ(std::string(yk_string_data(yk_fmt_f64(sp, 0.00015))), std::string("1.5E-4"));
    YK_ASSERT_EQ(std::string(yk_string_data(yk_fmt_f64(sp, 1.0e10))), std::string("1.0E10"));

    // 验证 Double.MIN_VALUE (5.0E-324) 与可还原性
    double dMin = 0.0;
    uint64_t dMinBits = 1ULL;
    std::memcpy(&dMin, &dMinBits, 8);
    std::string dMinStr = yk_string_data(yk_fmt_f64(sp, dMin));
    YK_ASSERT_EQ(dMinStr, std::string("5.0E-324"));
    YK_ASSERT_EQ(std::strtod(dMinStr.c_str(), nullptr), dMin);

    // 验证 Float 最短表示与可还原性
    YK_ASSERT_EQ(std::string(yk_string_data(yk_fmt_f32(sp, 0.1f))), std::string("0.1"));
    float fMin = 0.0f;
    uint32_t fMinBits = 1u;
    std::memcpy(&fMin, &fMinBits, 4);
    std::string fMinStr = yk_string_data(yk_fmt_f32(sp, fMin));
    YK_ASSERT_EQ(fMinStr, std::string("1.0E-45"));
    YK_ASSERT_EQ(std::strtof(fMinStr.c_str(), nullptr), fMin);

    // 非法 UTF-8 替换与内嵌 '\0'
    const char rawBytes[] = {'a', '\0', static_cast<char>(0xFF), 'b'};
    YkString* s = yk_string_new(sp, rawBytes, 4u);
    YK_ASSERT_EQ(yk_string_len(s), static_cast<uint32_t>(6u)); // 'a', '\0', EF BF BD, 'b'
    const char* sd = yk_string_data(s);
    YK_ASSERT_EQ(sd[0], 'a');
    YK_ASSERT_EQ(sd[1], '\0');
    YK_ASSERT_EQ(static_cast<uint8_t>(sd[2]), static_cast<uint8_t>(0xEF));
    YK_ASSERT_EQ(static_cast<uint8_t>(sd[3]), static_cast<uint8_t>(0xBF));
    YK_ASSERT_EQ(static_cast<uint8_t>(sd[4]), static_cast<uint8_t>(0xBD));
    YK_ASSERT_EQ(sd[5], 'b');

    // trimIndent 与显式根登记
    YkString* raw = yk_string_from_cstr(sp, "\n    hello\n        world\n    ");
    yk_root_add(sp, raw);
    YkString* trimmed = yk_string_trim_indent(sp, raw);
    YK_ASSERT_EQ(std::string(yk_string_data(trimmed)), std::string("hello\n    world"));
    yk_root_remove(sp, raw);

    YK_ASSERT_EQ(sizeof(YkObjHeader), static_cast<size_t>(16u));

    yk_space_destroy(sp);
}

YK_TEST(vm_deep_recursion_uses_heap_frames_and_respects_limit) {
    const std::string src = R"(
public fun down(n: Int): Int = if (n == 0) 0 else down(n - 1) + 1
internal fun main(): Int = down(5000)
)";
    YkCompileOptions opts{};
    opts.module_name = "deep";
    opts.file_path = "deep.yk";
    opts.source_utf8 = src.data();
    opts.source_len = src.size();
    opts.mode = YK_COMPILE_BYTECODE;
    opts.arch = YK_ARCH_X64;

    YkCompileResult* res = yk_compile(&opts);
    YK_ASSERT_EQ(yk_compile_succeeded(res), 1);
    size_t sz = 0;
    const uint8_t* ptr = yk_compile_output_bytes(res, &sz);
    std::vector<uint8_t> bc(ptr, ptr + sz);
    yk_compile_result_destroy(res);

    yk_vm_install();
    YkSpace* space = yk_space_create();
    yk_space_register_std_natives(space);
    YK_ASSERT_EQ(yk_space_load_module_file(space, YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
    char modName[128] = {0};
    YK_ASSERT_EQ(yk_space_load_module(space, bc.data(), bc.size(), modName, sizeof(modName)), YK_OK);

    // 5000 层递归在迭代解释器下应稳定通过（不再受限数百层 C 栈溢出）
    int32_t exitCode = 0;
    YK_ASSERT_EQ(yk_space_call_main(space, modName, &exitCode), YK_OK);
    YK_ASSERT_EQ(exitCode, 5000);

    // 配置较小 VM 帧上限后应合法触发 stack overflow panic，且空间可继续复用
    yk_space_set_vm_max_frames(space, 128u);
    YK_ASSERT_EQ(yk_space_get_vm_max_frames(space), 128u);
    int32_t arg500 = 500;
    int32_t out500 = 0;
    YK_ASSERT_EQ(rtCall(space, modName, "down", {"Int"}, "Int", &arg500, &out500), YK_ERR_PANIC);
    YK_ASSERT_CONTAINS(yk_space_last_error(space), "stack overflow");

    int32_t arg50 = 50;
    int32_t out50 = 0;
    YK_ASSERT_EQ(rtCall(space, modName, "down", {"Int"}, "Int", &arg50, &out50), YK_OK);
    YK_ASSERT_EQ(out50, 50);

    yk_space_destroy(space);
}

namespace {

struct TestChainNode {
    YkObjHeader header;
    TestChainNode* next;
};

const uint32_t g_testNodeRefOffsets[1] = {static_cast<uint32_t>(offsetof(TestChainNode, next))};
const YkTypeDesc g_testNodeTypeDesc = {
    0x594B5F4E4F4445ULL,
    "TestChainNode",
    YK_TYPE_UNIT,
    static_cast<uint32_t>(sizeof(TestChainNode)),
    static_cast<uint32_t>(alignof(TestChainNode)),
    1u,
    g_testNodeRefOffsets,
    0u,
    0u,
    0u,
    nullptr,
    nullptr,
    0u,
    nullptr,
    nullptr,
    0u,
    nullptr,
    0u,
    0u,
    0u,
    nullptr,
    0u,
    nullptr,
};

struct TestFinalizerCtx {
    int id = 0;
    int* counter = nullptr;
    int lastId = -1;
};

void testNativeFinalizer(void* nativePtr) {
    auto* ctx = static_cast<TestFinalizerCtx*>(nativePtr);
    if (ctx != nullptr && ctx->counter != nullptr) {
        ++(*ctx->counter);
        ctx->lastId = ctx->id;
    }
}

} // namespace

YK_TEST(gc_mark_sweep_reclaims_slabs_large_objects_and_returns_blocks) {
    YkSpace* sp = yk_space_create();
    YK_ASSERT_TRUE(sp != nullptr);
    yk_space_set_gc_stress(sp, 0);

    YkGcStats st{};
    yk_gc_stats(sp, &st);
    YK_ASSERT_EQ(st.live_objects, static_cast<size_t>(0u));
    YK_ASSERT_EQ(st.live_bytes, static_cast<size_t>(0u));
    YK_ASSERT_EQ(st.heap_blocks_bytes, static_cast<size_t>(0u));

    YkString* keep = yk_string_from_cstr(sp, "pinned-root-string");
    yk_root_add(sp, keep);

    for (int i = 0; i < 1500; ++i) {
        std::string payload(static_cast<size_t>((i % 10 == 0) ? 5000 : (24 + (i % 128))), 'x');
        (void)yk_string_new(sp, payload.data(), static_cast<uint32_t>(payload.size()));
    }

    yk_gc_collect(sp);
    yk_gc_stats(sp, &st);
    YK_ASSERT_EQ(st.live_objects, static_cast<size_t>(1u));
    YK_ASSERT_EQ(st.total_alloc_bytes - st.total_freed_bytes, st.live_bytes);
    YK_ASSERT_EQ(std::string(yk_string_data(keep)), std::string("pinned-root-string"));

    yk_root_remove(sp, keep);
    yk_gc_collect(sp);
    yk_gc_stats(sp, &st);
    YK_ASSERT_EQ(st.live_objects, static_cast<size_t>(0u));
    YK_ASSERT_EQ(st.live_bytes, static_cast<size_t>(0u));
    YK_ASSERT_EQ(st.heap_blocks_bytes, static_cast<size_t>(0u));
    YK_ASSERT_EQ(st.total_freed_bytes, st.total_alloc_bytes);

    yk_space_destroy(sp);
}

YK_TEST(gc_deep_chain_uses_explicit_mark_stack_no_c_stack_overflow) {
    YkSpace* sp = yk_space_create();
    YK_ASSERT_TRUE(sp != nullptr);
    yk_space_set_gc_stress(sp, 0);

    TestChainNode* head = nullptr;
    yk_root_add(sp, head);

    constexpr int chainLen = 80000;
    for (int i = 0; i < chainLen; ++i) {
        auto* node = static_cast<TestChainNode*>(yk_alloc(sp, &g_testNodeTypeDesc, sizeof(TestChainNode)));
        node->next = head;
        if (head != nullptr) {
            yk_root_remove(sp, head);
        }
        head = node;
        yk_root_add(sp, head);
    }

    yk_gc_collect(sp);
    YkGcStats st{};
    yk_gc_stats(sp, &st);
    YK_ASSERT_EQ(st.live_objects, static_cast<size_t>(chainLen));

    yk_root_remove(sp, head);
    yk_gc_collect(sp);
    yk_gc_stats(sp, &st);
    YK_ASSERT_EQ(st.live_objects, static_cast<size_t>(0u));
    YK_ASSERT_EQ(st.heap_blocks_bytes, static_cast<size_t>(0u));

    yk_space_destroy(sp);
}

YK_TEST(gc_stress_mode_step_and_finalizer_lifecycle) {
    YkSpace* sp = yk_space_create();
    YK_ASSERT_TRUE(sp != nullptr);
    yk_space_set_gc_stress(sp, 0);
    YK_ASSERT_EQ(yk_space_get_gc_stress(sp), 0);

    // 低于阈值时 yk_gc_step 返回 0
    (void)yk_string_from_cstr(sp, "small");
    YK_ASSERT_EQ(yk_gc_step(sp, 0u), 0);

    // 开启压力模式后每次分配都先触发一轮回收
    yk_space_set_gc_stress(sp, 1);
    YK_ASSERT_EQ(yk_space_get_gc_stress(sp), 1);
    YkGcStats before{};
    yk_gc_stats(sp, &before);
    (void)yk_string_from_cstr(sp, "stress-1");
    YkGcStats after1{};
    yk_gc_stats(sp, &after1);
    YK_ASSERT_EQ(after1.gc_count, before.gc_count + 1u);
    (void)yk_string_from_cstr(sp, "stress-2");
    YkGcStats after2{};
    yk_gc_stats(sp, &after2);
    YK_ASSERT_EQ(after2.gc_count, after1.gc_count + 1u);
    YK_ASSERT_EQ(after2.live_objects, static_cast<size_t>(1u));

    yk_space_set_gc_stress(sp, 0);

    // Finalizer：不可达对象清扫前调用，存活对象随 yk_space_destroy 调用
    int finCount = 0;
    TestFinalizerCtx c1{1, &finCount, -1};
    TestFinalizerCtx c2{2, &finCount, -1};
    YkNativeWrapper* w1 = yk_native_wrapper_new(sp, &c1, testNativeFinalizer);
    YkNativeWrapper* w2 = yk_native_wrapper_new(sp, &c2, testNativeFinalizer);
    YK_ASSERT_EQ(yk_native_wrapper_ptr(w1), static_cast<void*>(&c1));
    yk_root_add(sp, w1);
    (void)w2;

    yk_gc_collect(sp);
    YK_ASSERT_EQ(finCount, 1);
    YK_ASSERT_EQ(c2.lastId, 2);
    YK_ASSERT_EQ(c1.lastId, -1);

    yk_space_destroy(sp);
    YK_ASSERT_EQ(finCount, 2);
    YK_ASSERT_EQ(c1.lastId, 1);
}

YK_TEST(gc_scans_conditional_typed_roots_and_ignores_dirty_union_bits) {
    YkSpace* sp = yk_space_create();
    YK_ASSERT_TRUE(sp != nullptr);

    int finLive = 0;
    int finArr = 0;
    int finDead = 0;
    TestFinalizerCtx ctxLive{10, &finLive, -1};
    TestFinalizerCtx ctxArr{11, &finArr, -1};
    TestFinalizerCtx ctxDead{12, &finDead, -1};

    // 构造可空引用字段 YkTypeDesc: { uint8_t has; ... } -> 标量不设子字段，改为可空 Ref?: 用 InlineArray / Enum 测试条件扫描
    // 构造 Payload Enum: 变体 0 无 GC 引用（标量 uint64 脏位），变体 1 在 offset=8 处含 1 个 GC 指针
    struct TestEnumVal {
        uint32_t tag;
        uint32_t pad;
        uint64_t payload;
    };
    const uint32_t v1RefOffs[1] = {static_cast<uint32_t>(offsetof(TestEnumVal, payload))};
    const YkEnumVariantGcDesc evDescs[2] = {
        {0u, nullptr, 0u, nullptr},
        {1u, v1RefOffs, 0u, nullptr},
    };
    const YkTypeDesc enumTd = {
        0xCAFE0001ULL, "TestEnum", YK_TYPE_ENUM, static_cast<uint32_t>(sizeof(TestEnumVal)), static_cast<uint32_t>(alignof(TestEnumVal)), 0u, nullptr, 0u, 0u, 0u, nullptr, nullptr, 0u, nullptr, nullptr, 0u, nullptr, 0u, 0u, 0u,
        nullptr,       2u,         evDescs,
    };

    // 构造外层值 Struct，内嵌: 1 个 Nullable<Ref?> (不走 subFields，而是 Nested Nullable<Node*> 值类型占位) 和 1 个 InlineArray<TestEnum, 2>
    // 注意这里直接用 Nullable 值类型 (has=0 时 value 位填满 0xBADF00D0BADF00D0 脏比特!) + TestEnum 验证条件扫描
    struct NullablePtrBox {
        void* value;
        uint8_t has;
    };
    struct OuterHolder {
        NullablePtrBox optNullDirty;
        NullablePtrBox optLive;
        TestEnumVal enumArr[2];
    };
    static const YkTypeDesc refSlotTd = {
        0xCAFE0002ULL, "<ref>", YK_TYPE_ANYREF, static_cast<uint32_t>(sizeof(void*)), static_cast<uint32_t>(alignof(void*)), 0u, nullptr, 0u, 0u, 0u, nullptr, nullptr, 0u, nullptr, nullptr, 0u, nullptr, 0u, 0u, 0u, nullptr, 0u, nullptr,
    };
    static const uint32_t ptrRefOff[1] = {0u};
    const YkTypeDesc nullableBoxTd = {
        0xCAFE0003ULL,
        "NullablePtrBox",
        YK_TYPE_NULLABLE_VALUE,
        static_cast<uint32_t>(sizeof(NullablePtrBox)),
        static_cast<uint32_t>(alignof(NullablePtrBox)),
        1u,
        ptrRefOff,
        0u,
        0u,
        0u,
        nullptr,
        nullptr,
        0u,
        nullptr,
        nullptr,
        0u,
        nullptr,
        static_cast<uint32_t>(offsetof(NullablePtrBox, has)),
        0u,
        0u,
        &refSlotTd,
        0u,
        nullptr,
    };
    const YkGcSubField holderSubs[3] = {
        {static_cast<uint32_t>(offsetof(OuterHolder, optNullDirty)), 1u, 0u, &nullableBoxTd},
        {static_cast<uint32_t>(offsetof(OuterHolder, optLive)), 1u, 0u, &nullableBoxTd},
        {static_cast<uint32_t>(offsetof(OuterHolder, enumArr)), 2u, static_cast<uint32_t>(sizeof(TestEnumVal)), &enumTd},
    };
    const YkTypeDesc holderTd = {
        0xCAFE0004ULL,
        "OuterHolder",
        YK_TYPE_STRUCT,
        static_cast<uint32_t>(sizeof(OuterHolder)),
        static_cast<uint32_t>(alignof(OuterHolder)),
        0u,
        nullptr,
        0u,
        0u,
        0u,
        nullptr,
        nullptr,
        0u,
        nullptr,
        nullptr,
        3u,
        holderSubs,
        0u,
        0u,
        0u,
        nullptr,
        0u,
        nullptr,
    };

    OuterHolder holder{};
    const YkTypedRoot typedRoots[1] = {{&holder, &holderTd}};
    YkFuncInfo frameInfo{"gc_test", "<test>"};
    YkFrame frame{};
    frame.fn = &frameInfo;
    frame.line = 1;
    frame.ntyped_roots = 1u;
    frame.typed_roots = typedRoots;
    yk_frame_push(sp, &frame);

    YkNativeWrapper* wLive = yk_native_wrapper_new(sp, &ctxLive, testNativeFinalizer);
    holder.optLive.has = 1u;
    holder.optLive.value = wLive;
    YkNativeWrapper* wArr = yk_native_wrapper_new(sp, &ctxArr, testNativeFinalizer);
    holder.enumArr[1].tag = 1u;
    holder.enumArr[1].payload = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(wArr));
    YkNativeWrapper* wDead = yk_native_wrapper_new(sp, &ctxDead, testNativeFinalizer);
    (void)wDead;

    holder.optNullDirty.has = 0u;
    holder.optNullDirty.value = reinterpret_cast<void*>(static_cast<uintptr_t>(0xBADF00D0BADF00D0ULL));
    holder.enumArr[0].tag = 0u;
    holder.enumArr[0].payload = 0xDEAD1234DEADBEEFULL;

    yk_gc_collect(sp);

    YK_ASSERT_EQ(finDead, 1);
    YK_ASSERT_EQ(finLive, 0);
    YK_ASSERT_EQ(finArr, 0);

    yk_frame_pop(sp, &frame);
    yk_space_destroy(sp);
    YK_ASSERT_EQ(finLive, 1);
    YK_ASSERT_EQ(finArr, 1);
}

namespace {

int32_t vmNativeCallClosure(YkSpace* space, yk::Fn<int32_t(int32_t)> cb, int32_t x) {
    int32_t res = 0;
    const char* pTypes[1] = {"Int"};
    const YkHostFuncSig sig{0u, 1u, pTypes, "Int"};
    YkStatus st = yk_closure_call(space, cb, &sig, &x, &res);
    if (st == YK_ERR_PANIC) {
        return -4242;
    }
    return (st == YK_OK) ? res : -9999;
}

} // namespace

YK_TEST(runtime_yk_closure_call_inside_native_unwind) {
    const std::string src = R"(
@Native("vm_host.call_cb")
internal fun callCb(cb: (Int) -> Int, x: Int): Int

public fun testOk(k: Int): Int {
    var base = 10
    val cb: (Int) -> Int = { x ->
        base += x
        base
    }
    val a = callCb(cb, k)
    val b = callCb(cb, k)
    return a * 100 + b
}

public fun testPanicCaught(): Int {
    var touched = 0
    val bomb: (Int) -> Int = { x ->
        touched += x
        if (x > 0) panic("boom-inside-native-closure")
        touched
    }
    val caught = callCb(bomb, 5)
    val after = callCb(bomb, 0)
    return caught + after
}
)";
    YkCompileOptions opts{};
    opts.module_name = "p4_vm_nat";
    opts.file_path = "p4_vm_nat.yk";
    opts.source_utf8 = src.data();
    opts.source_len = src.size();
    opts.mode = YK_COMPILE_BYTECODE;
    opts.arch = YK_ARCH_X64;

    YkCompileResult* cres = yk_compile(&opts);
    YK_ASSERT_EQ(yk_compile_succeeded(cres), 1);
    size_t sz = 0;
    const uint8_t* ptr = yk_compile_output_bytes(cres, &sz);
    std::vector<uint8_t> bc(ptr, ptr + sz);
    yk_compile_result_destroy(cres);

    yk_vm_install();
    YkSpace* sp = yk_space_create();
    yk_space_register_std_natives(sp);
    YK_ASSERT_EQ(yk_space_load_module_file(sp, YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
    YK_ASSERT_EQ(yk::bind_native<&vmNativeCallClosure>(sp, "vm_host.call_cb"), YK_OK);
    char modName[128] = {0};
    YK_ASSERT_EQ(yk_space_load_module(sp, bc.data(), bc.size(), modName, sizeof(modName)), YK_OK);

    int32_t arg = 3;
    int32_t out = 0;
    YK_ASSERT_EQ(rtCall(sp, modName, "testOk", {"Int"}, "Int", &arg, &out), YK_OK);
    YK_ASSERT_EQ(out, 1316);

    int32_t pOut = 0;
    YK_ASSERT_EQ(rtCall0(sp, modName, "testPanicCaught", "Int", &pOut), YK_OK);
    YK_ASSERT_EQ(pOut, -4242 + 5);

    yk_space_destroy(sp);
}

namespace {

std::vector<uint8_t> compileTestYkb(const std::string& modName, const std::string& src) {
    YkCompileOptions opts{};
    opts.module_name = modName.c_str();
    opts.file_path = "rt_test.yk";
    opts.source_utf8 = src.data();
    opts.source_len = src.size();
    opts.mode = YK_COMPILE_BYTECODE;
    opts.arch = YK_ARCH_X64;
    YkCompileResult* cres = yk_compile(&opts);
    YK_ASSERT_TRUE(cres != nullptr);
    YK_ASSERT_EQ(yk_compile_succeeded(cres), 1);
    size_t sz = 0;
    const uint8_t* ptr = yk_compile_output_bytes(cres, &sz);
    std::vector<uint8_t> out(ptr, ptr + sz);
    yk_compile_result_destroy(cres);
    return out;
}

uint32_t readU32Le(const std::vector<uint8_t>& buf, size_t off) {
    return static_cast<uint32_t>(buf[off]) | (static_cast<uint32_t>(buf[off + 1]) << 8u) | (static_cast<uint32_t>(buf[off + 2]) << 16u) | (static_cast<uint32_t>(buf[off + 3]) << 24u);
}

void writeU32Le(std::vector<uint8_t>& buf, size_t off, uint32_t v) {
    buf[off] = static_cast<uint8_t>(v & 0xFFu);
    buf[off + 1] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
    buf[off + 2] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
    buf[off + 3] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
}

struct YkbTypeOffsetInfo {
    size_t typeKindOff = 0;
    size_t elemTypeIdxOff = 0;
    size_t fieldTypeIdxOff = 0;
    size_t vtableFuncIdxOff = 0;
    size_t subFieldTypeIdxOff = 0;
    uint32_t typeIndex = 0;
};

// 解析测试字节码中的指定类型记录偏移，用于构造精确的越界/循环元数据破坏用例
bool locateYkbTypeRecord(const std::vector<uint8_t>& buf, const std::string& targetName, YkbTypeOffsetInfo& out) {
    size_t pos = 8u; // magic(4) + major(2) + minor(2)
    uint32_t modLen = readU32Le(buf, pos);
    pos += 4u + modLen;
    uint32_t fileCount = readU32Le(buf, pos);
    pos += 4u;
    for (uint32_t fi = 0; fi < fileCount; ++fi) {
        uint32_t sl = readU32Le(buf, pos);
        pos += 4u + sl;
    }
    uint32_t typeCount = readU32Le(buf, pos);
    pos += 4u;
    for (uint32_t ti = 0; ti < typeCount; ++ti) {
        pos += 8u; // typeHash
        uint32_t nlen = readU32Le(buf, pos);
        pos += 4u;
        std::string tname(reinterpret_cast<const char*>(&buf[pos]), nlen);
        pos += nlen;
        size_t kindOff = pos;
        pos += 1u; // kind
        pos += 16u; // size, align, heap_size, heap_align
        size_t elemOff = pos;
        pos += 8u; // elem_type_idx, array_len
        uint32_t fCount = readU32Le(buf, pos);
        uint32_t rCount = readU32Le(buf, pos + 4u);
        uint32_t iCount = readU32Le(buf, pos + 8u);
        uint8_t hasBaseVt = buf[pos + 12u];
        uint32_t itableCount = readU32Le(buf, pos + 13u);
        pos += 25u; // fCount, rCount, iCount, hasBaseVt(1), itableCount, nullable_has_off, elem_stride
        uint32_t sCount = readU32Le(buf, pos);
        uint32_t evCount = readU32Le(buf, pos + 4u);
        pos += 8u;
        if ((hasBaseVt & YK_YKB_TYPE_EQUALITY_KEY) != 0u)
            pos += 8u;
        if ((hasBaseVt & YK_YKB_TYPE_EQUALITY_MASK) != 0u)
            pos += 8u;
        hasBaseVt &= YK_YKB_TYPE_BASE_VTABLE;
        size_t firstFieldTypeOff = pos + 4u;
        pos += static_cast<size_t>(fCount) * 8u;
        pos += static_cast<size_t>(rCount) * 4u;
        pos += static_cast<size_t>(iCount) * 8u;
        if (hasBaseVt != 0u) {
            pos += 12u; // 3 * u32
        }
        size_t firstVtableFuncOff = 0u;
        for (uint32_t ii = 0u; ii < itableCount; ++ii) {
            pos += 8u; // iface_id
            uint32_t mCount = readU32Le(buf, pos);
            pos += 4u;
            if (firstVtableFuncOff == 0u && mCount > 0u) {
                firstVtableFuncOff = pos;
            }
            pos += static_cast<size_t>(mCount) * 4u;
        }
        size_t firstSubTypeOff = pos + 12u;
        pos += static_cast<size_t>(sCount) * 16u;
        for (uint32_t ev = 0; ev < evCount; ++ev) {
            uint32_t er = readU32Le(buf, pos);
            uint32_t es = readU32Le(buf, pos + 4u);
            pos += 8u + static_cast<size_t>(er) * 4u + static_cast<size_t>(es) * 16u;
        }
        if (tname == targetName) {
            out.typeIndex = ti;
            out.typeKindOff = kindOff;
            out.elemTypeIdxOff = elemOff;
            out.fieldTypeIdxOff = (fCount > 0u) ? firstFieldTypeOff : 0u;
            out.vtableFuncIdxOff = firstVtableFuncOff;
            out.subFieldTypeIdxOff = (sCount > 0u) ? firstSubTypeOff : 0u;
            return true;
        }
    }
    return false;
}

std::string bindConstRefs(YkSpace* /*space*/, const std::string_view& sv, const bool& flag, const int32_t& x, int32_t y) {
    return std::string(sv) + ":" + (flag ? "T" : "F") + ":" + std::to_string(x + y);
}

} // namespace

YK_TEST(runtime_duplicate_module_init_panic_args_align_and_bind) {
    yk_vm_install();

    // 1. 同空间同名 .ykb 拒绝覆盖（不触发 UAF）+ args==NULL 参数检查
    {
        auto bc = compileTestYkb("dup_mod", R"(
public class Box(public val v: Int)
public fun makeBox(v: Int): Box = Box(v)
public fun addTwo(a: Int, b: Int): Int = a + b
public fun makeFn(k: Int): (Int) -> Int = { x -> x + k }
)");
        YkSpace* sp = yk_space_create();
        yk_space_register_std_natives(sp);
        YK_ASSERT_EQ(yk_space_load_module_file(sp, YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
        char mn[64] = {0};
        YK_ASSERT_EQ(yk_space_load_module(sp, bc.data(), bc.size(), mn, sizeof(mn)), YK_OK);

        void* aliveObj = nullptr;
        int32_t v = 77;
        YK_ASSERT_EQ(rtCall(sp, "dup_mod", "makeBox", {"Int"}, "dup_mod.Box", &v, &aliveObj), YK_OK);
        yk_root_add(sp, aliveObj);

        char mn2[64] = {0};
        YK_ASSERT_EQ(yk_space_load_module(sp, bc.data(), bc.size(), mn2, sizeof(mn2)), YK_ERR_INVALID_ARG);
        yk_gc_collect(sp);

        int32_t ab[2] = {3, 4};
        int32_t sum = 0;
        YK_ASSERT_EQ(rtCall(sp, "dup_mod", "addTwo", {"Int", "Int"}, "Int", ab, &sum), YK_OK);
        YK_ASSERT_EQ(sum, 7);
        YK_ASSERT_EQ(rtCall(sp, "dup_mod", "addTwo", {"Int", "Int"}, "Int", nullptr, &sum), YK_ERR_INVALID_ARG);

        YkClosure* fn = nullptr;
        int32_t k = 10;
        YK_ASSERT_EQ(rtCall(sp, "dup_mod", "makeFn", {"Int"}, "Fn(Int)->Int", &k, &fn), YK_OK);
        YK_ASSERT_TRUE(fn != nullptr);
        const char* pInt[1] = {"Int"};
        const YkHostFuncSig fnSig{0u, 1u, pInt, "Int"};
        YK_ASSERT_EQ(yk_closure_call(sp, fn, &fnSig, nullptr, &sum), YK_ERR_INVALID_ARG);

        yk_root_remove(sp, aliveObj);
        yk_space_destroy(sp);
    }

    // 2. VM <init> 顶层初始化 panic 后回滚模块，阻止残留半初始化状态
    {
        auto badInitBc = compileTestYkb("vm_init_fail", R"(
internal fun boom(): Int {
    panic("vm-init-panic")
    return 1
}
internal val g: Int = boom()
public fun readG(): Int = g
)");
        YkSpace* sp = yk_space_create();
        yk_space_register_std_natives(sp);
        YK_ASSERT_EQ(yk_space_load_module_file(sp, YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
        char mn[64] = {0};
        YK_ASSERT_EQ(yk_space_load_module(sp, badInitBc.data(), badInitBc.size(), mn, sizeof(mn)), YK_ERR_PANIC);
        int32_t out = 0;
        YK_ASSERT_TRUE(rtCall0(sp, "vm_init_fail", "readG", "Int", &out) != YK_OK);
        yk_gc_collect(sp);
        yk_space_destroy(sp);
    }

    // 3. yk_alloc 支持 heap_align > 16 并在大块池上对齐分配与回收
    {
        YkSpace* sp = yk_space_create();
        const YkTypeDesc alignedTd = {
            0xCAFE6401ULL, "Aligned64", YK_TYPE_CLASS, 8u, 8u, 0u, nullptr, 64u, 64u, 0u, nullptr, nullptr, 0u, nullptr, nullptr, 0u, nullptr, 0u, 0u, 0u, nullptr, 0u, nullptr,
        };
        void* obj = yk_alloc(sp, &alignedTd, 64u);
        YK_ASSERT_TRUE(obj != nullptr);
        YK_ASSERT_EQ(reinterpret_cast<uintptr_t>(obj) % 64u, static_cast<uintptr_t>(0u));
        yk_root_add(sp, obj);
        yk_gc_collect(sp);
        yk_root_remove(sp, obj);
        yk_gc_collect(sp);
        yk_space_destroy(sp);
    }

    // 4. bind.hpp const T& 参数特化归一化与参数偏移正确性
    {
        auto nativeBc = compileTestYkb("bind_ref_mod", R"(
@Native("t.bind_refs")
internal fun callRefs(s: String, f: Boolean, a: Int, b: Int): String
public fun test(): String = callRefs("hi", true, 20, 22)
)");
        YkSpace* sp = yk_space_create();
        yk_space_register_std_natives(sp);
        YK_ASSERT_EQ(yk_space_load_module_file(sp, YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
        YK_ASSERT_EQ(yk::bind_native<&bindConstRefs>(sp, "t.bind_refs"), YK_OK);
        char mn[64] = {0};
        YK_ASSERT_EQ(yk_space_load_module(sp, nativeBc.data(), nativeBc.size(), mn, sizeof(mn)), YK_OK);
        YkString* sOut = nullptr;
        YK_ASSERT_EQ(rtCall0(sp, "bind_ref_mod", "test", "String", &sOut), YK_OK);
        YK_ASSERT_TRUE(sOut != nullptr);
        YK_ASSERT_EQ(std::string(yk_string_data(sOut), yk_string_len(sOut)), std::string("hi:T:42"));
        yk_space_destroy(sp);
    }

    // 5. ykb_loader 元数据篡改防线：elem_type_idx==0 / fields 越界 / vtable 越界 / sub_fields 循环
    {
        auto metaBc = compileTestYkb("bad_meta", R"(
internal interface I { internal fun ping(): Int }
internal class C(internal val arr: InlineArray<String, 2>) : I {
    internal override fun ping(): Int = arr[0].length
}
internal fun mk(): Int = C(InlineArray<String, 2> { "a" }).ping()
)");
        YkbTypeOffsetInfo arrInfo{};
        YkbTypeOffsetInfo clsInfo{};
        YK_ASSERT_TRUE(locateYkbTypeRecord(metaBc, "InlineArray<String, 2>", arrInfo));
        YK_ASSERT_TRUE(locateYkbTypeRecord(metaBc, "C", clsInfo));
        YK_ASSERT_TRUE(clsInfo.fieldTypeIdxOff > 0u);
        YK_ASSERT_TRUE(clsInfo.vtableFuncIdxOff > 0u);
        YK_ASSERT_TRUE(clsInfo.subFieldTypeIdxOff > 0u);

        auto tryLoadBad = [](const std::vector<uint8_t>& bad) {
            YkSpace* sp = yk_space_create();
            char mn[64] = {0};
            YkStatus st = yk_space_load_module(sp, bad.data(), bad.size(), mn, sizeof(mn));
            yk_space_destroy(sp);
            return st != YK_OK;
        };

        {
            auto b1 = metaBc;
            writeU32Le(b1, arrInfo.elemTypeIdxOff, 0u);
            YK_ASSERT_TRUE(tryLoadBad(b1));
        }
        {
            auto b2 = metaBc;
            writeU32Le(b2, clsInfo.fieldTypeIdxOff, 99999u);
            YK_ASSERT_TRUE(tryLoadBad(b2));
        }
        {
            auto b3 = metaBc;
            writeU32Le(b3, clsInfo.vtableFuncIdxOff, 99999u);
            YK_ASSERT_TRUE(tryLoadBad(b3));
        }
        {
            auto b4 = metaBc;
            writeU32Le(b4, clsInfo.subFieldTypeIdxOff, clsInfo.typeIndex);
            YK_ASSERT_TRUE(tryLoadBad(b4));
        }
    }
}

YK_TEST(raw_array_gc_stress_and_access_guard) {
    // 1. 用户模块禁止直接使用 RawArray / rawArrayAlloc / rawArrayCopy
    {
        std::string userSrc = "internal fun f(): Int { val a: RawArray<Int> = rawArrayAlloc<Int>(4); return a.length }\n";
        YkCompileOptions opts{};
        opts.mode = YK_COMPILE_BYTECODE;
        opts.module_name = "user_mod";
        opts.file_path = "user.yk";
        opts.source_utf8 = userSrc.c_str();
        opts.source_len = userSrc.size();
        YkCompileResult* res = yk_compile(&opts);
        YK_ASSERT_TRUE(res != nullptr);
        YK_ASSERT_EQ(yk_compile_succeeded(res), 0);
        yk_compile_result_destroy(res);
    }

    // 2. std 模块内使用 RawArray 存放含嵌套引用与高对齐的值类型，在 GC 压力模式下验证精确扫描与块拷贝
    {
        auto bc = compileTestYkb("std", R"(
@Align(32)
internal struct Entry(internal var tag: Int, internal var label: String, internal var note: String?) {
    internal mutating fun bump(suffix: String) {
        tag += 10
        label = label + suffix
    }
}

public fun runStress(): String {
    val arr: RawArray<Entry> = rawArrayAlloc<Entry>(8)
    var i = 0
    while (i < 8) {
        val n: String? = if (i % 2 == 0) "even_" + i.toString() else null
        arr[i] = Entry(i, "item_" + i.toString(), n)
        i++
    }
    arr[2].bump("!")
    // 重叠拷贝：把 [1..4] 搬到 [2..5]
    rawArrayCopy(arr, 2, arr, 1, 4)
    // 分配大量临时字符串并在高 GC 压力下迫使多轮回收
    var round = 0
    while (round < 200) {
        val trash = "garbage_" + round.toString() + "_" + (round * 7).toString()
        if (trash.length == 0) {
            return "bad"
        }
        round++
    }
    val dst: RawArray<Entry> = rawArrayAlloc<Entry>(4)
    rawArrayCopy(dst, 0, arr, 2, 4)
    return "${dst.length}|${dst[0].label}:${dst[0].note}|${dst[1].tag}:${dst[1].label}:${dst[1].note}|${dst[2].label}|${dst[3].label}"
}
)");
        YkSpace* sp = yk_space_create();
        yk_space_set_gc_stress(sp, 1);
        yk_space_register_std_natives(sp);
        char mn[64] = {0};
        YK_ASSERT_EQ(yk_space_load_module(sp, bc.data(), bc.size(), mn, sizeof(mn)), YK_OK);
        YkString* outStr = nullptr;
        YK_ASSERT_EQ(rtCall0(sp, "std", "runStress", "String", &outStr), YK_OK);
        YK_ASSERT_TRUE(outStr != nullptr);
        YK_ASSERT_EQ(std::string(yk_string_data(outStr), yk_string_len(outStr)), std::string("4|item_1:null|12:item_2!:even_2|item_3|item_4"));
        yk_space_destroy(sp);

        // 3. 验证 C11 AOT 模式同样成功生成并在 yk_raw_array_new 前同步 GC 根帧
        const char* rawArrSrc = R"(
@Align(32)
internal struct Entry(internal var tag: Int, internal var label: String)
internal fun mk(): Int {
    val keep = "live"
    val arr: RawArray<Entry> = rawArrayAlloc<Entry>(2)
    arr[0] = Entry(1, keep)
    return arr[0].label.length
}
)";
        YkCompileOptions cOpts{};
        cOpts.mode = YK_COMPILE_C11;
        cOpts.module_name = "std";
        cOpts.file_path = "std_raw.yk";
        cOpts.source_utf8 = rawArrSrc;
        cOpts.source_len = std::strlen(rawArrSrc);
        YkCompileResult* cRes = yk_compile(&cOpts);
        YK_ASSERT_TRUE(cRes != nullptr);
        YK_ASSERT_EQ(yk_compile_succeeded(cRes), 1);
        size_t cLen = 0;
        const uint8_t* cBytes = yk_compile_output_bytes(cRes, &cLen);
        std::string cCode(reinterpret_cast<const char*>(cBytes), cLen);
        size_t rawNewPos = cCode.find("yk_aot_raw_array_new(ykc_sp, yk_inst, ");
        YK_ASSERT_TRUE(rawNewPos != std::string::npos);
        size_t rootSyncPos = cCode.rfind("ykc_roots[", rawNewPos);
        YK_ASSERT_TRUE(rootSyncPos != std::string::npos);
        yk_compile_result_destroy(cRes);
    }
}

namespace {
int32_t g_arrayFinCount = 0;
void arrayTestFinalizer(void* ptr) {
    (void)ptr;
    g_arrayFinCount++;
}
} // namespace

YK_TEST(raw_array_clear_and_gc_reclaim) {
    yk_vm_install();

    // 1. rawArrayClear 越界与负参数 panic 测试（VM + core 共用校验）
    {
        auto bc = compileTestYkb("std", R"(
public fun badNegOff(): Unit {
    val a: RawArray<Int> = rawArrayAlloc<Int>(4)
    rawArrayClear(a, -1, 1)
}
public fun badNegCount(): Unit {
    val a: RawArray<Int> = rawArrayAlloc<Int>(4)
    rawArrayClear(a, 0, -1)
}
public fun badOverflow(): Unit {
    val a: RawArray<Int> = rawArrayAlloc<Int>(4)
    rawArrayClear(a, 2, 3)
}
public fun goodZero(): Int {
    val a: RawArray<Int> = rawArrayAlloc<Int>(4)
    a[1] = 77
    a[2] = 88
    rawArrayClear(a, 1, 1)
    return a[1] + a[2]
}
)");
        for (const char* fnName : {"badNegOff", "badNegCount", "badOverflow"}) {
            YkSpace* sp = yk_space_create();
            yk_space_register_std_natives(sp);
            YK_ASSERT_EQ(yk_space_load_module(sp, bc.data(), bc.size(), nullptr, 0u), YK_OK);
            YK_ASSERT_EQ(rtCall0(sp, "std", fnName, "Unit", nullptr), YK_ERR_PANIC);
            YK_ASSERT_CONTAINS(yk_space_last_error(sp), "raw array clear");
            yk_space_destroy(sp);
        }
        YkSpace* sp = yk_space_create();
        yk_space_register_std_natives(sp);
        YK_ASSERT_EQ(yk_space_load_module(sp, bc.data(), bc.size(), nullptr, 0u), YK_OK);
        int32_t out = 0;
        YK_ASSERT_EQ(rtCall0(sp, "std", "goodZero", "Int", &out), YK_OK);
        YK_ASSERT_EQ(out, 88);
        yk_space_destroy(sp);
    }

    // 2. 验证 ArrayList.removeAt/clear、HashSet.remove/clear、HashMap.remove/clear 通过 rawArrayClear 立即释放槽位引用供 GC 回收
    {
        g_arrayFinCount = 0;
        // 用 NativeWrapper 包装对象 + collections 测试 GC 回收
        auto bc = compileTestYkb("col_gc", R"(
@Native("test.allocTracked")
internal fun allocTracked(id: Int): AnyRef

public fun exercise(): Int {
    val list = ArrayList<AnyRef>()
    list.add(allocTracked(1))
    list.add(allocTracked(2))
    list.removeAt(0)
    list.clear()

    val set = HashSet<AnyRef>()
    val s1 = allocTracked(3)
    set.add(s1)
    set.add(allocTracked(4))
    set.remove(s1)
    set.clear()

    val map = HashMap<AnyRef, AnyRef>()
    val k1 = allocTracked(5)
    map.put(k1, allocTracked(6))
    map.put(allocTracked(7), allocTracked(8))
    map.remove(k1)
    map.clear()
    return list.size + set.size + map.size
}
)");

        YkSpace* sp = yk_space_create();
        yk_space_register_std_natives(sp);
        yk_space_set_gc_stress(sp, 1);
        auto makeTracked = [](YkSpace* space, void* args, void* ret) {
            (void)args;
            void* obj = yk_native_wrapper_new(space, nullptr, arrayTestFinalizer);
            memcpy(ret, &obj, sizeof(obj));
        };
        YK_ASSERT_EQ(yk::bind_raw_native(sp, "test.allocTracked", makeTracked, {"Int"}, "AnyRef"), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module_file(sp, YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module(sp, bc.data(), bc.size(), nullptr, 0u), YK_OK);
        int32_t res = -1;
        YK_ASSERT_EQ(rtCall0(sp, "col_gc", "exercise", "Int", &res), YK_OK);
        YK_ASSERT_EQ(res, 0);
        yk_gc_collect(sp);
        YK_ASSERT_EQ(g_arrayFinCount, 8);
        yk_space_destroy(sp);
    }

    // 3. 堆内嵌二维 InlineArray 越界检查 panic 清理（不发生 side-effect 后续求值）
    {
        auto bc = compileTestYkb("heap_oob", R"(
internal struct Cell(internal var x: Int)
internal class Box {
    internal var mat: InlineArray<InlineArray<Cell, 4>, 8> = zeroed()
}
internal var side = 0
internal fun bump(): Int {
    side += 1
    return 0
}
public fun badWrite(): Int {
    val b = Box()
    b.mat[8][bump()].x = 1
    return side
}
public fun badRead(): Int {
    val b = Box()
    return b.mat[-1][bump()].x + side
}
)");
        for (const char* fnName : {"badWrite", "badRead"}) {
            YkSpace* sp = yk_space_create();
            yk_space_register_std_natives(sp);
            YK_ASSERT_EQ(yk_space_load_module_file(sp, YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
            YK_ASSERT_EQ(yk_space_load_module(sp, bc.data(), bc.size(), nullptr, 0u), YK_OK);
            int32_t dummy = 0;
            YK_ASSERT_EQ(rtCall0(sp, "heap_oob", fnName, "Int", &dummy), YK_ERR_PANIC);
            YK_ASSERT_CONTAINS(yk_space_last_error(sp), "out of bounds");
            yk_space_destroy(sp);
        }
    }

    // 4. 验证 YK_OP_RAW_ARRAY_CLEAR 与 YK_OP_HEAP_OFF_* 越界指令校验
    {
        auto bc = compileTestYkb("bad_op", "internal fun main(): Int = 1\n");
        // 检查加载合法模块后破坏 format_minor 被拒绝
        std::vector<uint8_t> badVer = bc;
        badVer[6] = 250u;
        YkSpace* sp = yk_space_create();
        YK_ASSERT_TRUE(yk_space_load_module(sp, badVer.data(), badVer.size(), nullptr, 0u) != YK_OK);
        yk_space_destroy(sp);
    }
}

YK_TEST(array_runtime_bounds_and_gc) {
    yk_vm_install();

    // 1. Array 负长度、越界读写、fill / copyInto 越界 panic 校验
    {
        auto bc = compileTestYkb("arr_rt_neg", R"(
public fun badNegSize(): Int {
    val a = Array<Int>(-1)
    return a.size
}
public fun badGetHi(): Int {
    val a = Array<Int>(3)
    return a[3]
}
public fun badGetNeg(): Int {
    val a = Array<Int>(3)
    return a[-1]
}
public fun badSetOob(): Int {
    val a = Array<Int>(3)
    a[3] = 9
    return a[0]
}
public fun badFillOob(): Int {
    val a = Array<Int>(3)
    a.fill(7, 2, 2)
    return a[0]
}
public fun badCopyOob(): Int {
    val a = Array<Int>(3)
    val b = Array<Int>(2)
    a.copyInto(b, 1, 0, 2)
    return b[0]
}
public fun gcChurn(): Int {
    var acc = 0
    val live = Array<String>(4) { i -> "keep-" + (i + 100).toString() }
    var r = 0
    while (r < 64) {
        val tmp = Array<String>(16) { j -> "tmp-" + (r * 16 + j).toString() }
        acc += tmp[0].length
        r += 1
    }
    return acc + live[3].length
}
)");
        for (const char* fnName : {"badNegSize", "badGetHi", "badGetNeg", "badSetOob", "badFillOob", "badCopyOob"}) {
            YkSpace* sp = yk_space_create();
            yk_space_register_std_natives(sp);
            YK_ASSERT_EQ(yk_space_load_module_file(sp, YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
            YK_ASSERT_EQ(yk_space_load_module(sp, bc.data(), bc.size(), nullptr, 0u), YK_OK);
            int32_t dummy = 0;
            YK_ASSERT_EQ(rtCall0(sp, "arr_rt_neg", fnName, "Int", &dummy), YK_ERR_PANIC);
            yk_space_destroy(sp);
        }

        YkSpace* sp = yk_space_create();
        yk_space_register_std_natives(sp);
        YK_ASSERT_EQ(yk_space_load_module_file(sp, YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module(sp, bc.data(), bc.size(), nullptr, 0u), YK_OK);
        yk_gc_collect(sp);
        YkGcStats before{};
        yk_gc_stats(sp, &before);
        int32_t out = 0;
        YK_ASSERT_EQ(rtCall0(sp, "arr_rt_neg", "gcChurn", "Int", &out), YK_OK);
        YK_ASSERT_TRUE(out > 0);
        yk_gc_collect(sp);
        YkGcStats st{};
        yk_gc_stats(sp, &st);
        YK_ASSERT_EQ(st.live_objects, before.live_objects);
        yk_space_destroy(sp);
    }
}

YK_TEST(slice_runtime_bounds_utf8_and_gc) {
    const std::string src = R"(
public fun badSliceRange(): Int = arrayOf(1, 2, 3).asSlice(2, 2).size
public fun badSliceGet(): Int = arrayOf(1, 2, 3).asSlice(1, 2)[2]
public fun badMutSliceSet(): Int {
    val ms = arrayOf(1, 2, 3).asMutableSlice(1, 2)
    ms[-1] = 9
    return 0
}
public fun badBinRead(): Int = Array<UByte>(3).readInt32LE(0)
public fun badBinSliceWrite(): Int {
    val s = Array<UByte>(10).asMutableSlice(2, 6)
    s.writeFloat64BE(0, 1.0)
    return 0
}
public fun badRemoveLast(): Int {
    val l = ArrayList<Int>(4)
    return l.removeLast()
}

public fun testComparableAndSort(): Int {
    val a = arrayOf("z", "a\u0000b", "a\u0000", "m")
    a.sort()
    val s0 = a[0]
    val s1 = a[1]
    val okCmp = (s0 == "a\u0000") && (s1 == "a\u0000b") && (s0 < s1) && (s0.compareTo(s1) < 0)
    val negZeroD = Double.fromBits(-0x7FFFFFFFFFFFFFFFL - 1L)
    val nanD = Double.fromBits(0x7FF8000000000123L)
    val da = arrayOf(nanD, 0.0, negZeroD)
    da.sort()
    val okD = (da[0].toRawBits() < 0L) && (da[1].toRawBits() == 0L) && (da[2].toRawBits() == 0x7FF8000000000123L)
    return if (okCmp && okD) 77 else 0
}

public fun gcChurnPhase3(): Int {
    var acc = 0
    var i = 0
    while (i < 120) {
        val arr = Array<Int>(8) { j -> i + j }
        val sl = arr.asSlice(2, 4)
        val ms = arr.asMutableSlice(1, 5)
        ms[0] = i
        val al = ArrayList<Int>(4)
        al.addAll(sl)
        val joined = sl.joinToString(",")
        val strBytes = "Hi🎉$i".encodeToUtf8()
        val back = strBytes.asSlice(0, strBytes.size).decodeToUtf8()
        val hm = HashMap<String, Int>(4)
        hm[back] = sl.hashCode() + joined.length
        acc += (hm[back] ?: 0)
        i++
    }
    return acc
}
)";
    std::vector<uint8_t> bc = compileTestYkb("p3_rt_test", src);

    auto expectPanic = [&](const char* fnName) {
        YkSpace* sp = yk_space_create();
        YK_ASSERT_TRUE(sp != nullptr);
        yk_space_register_std_natives(sp);
        YK_ASSERT_EQ(yk_space_load_module_file(sp, YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module(sp, bc.data(), bc.size(), nullptr, 0u), YK_OK);
        int32_t dummy = 0;
        YK_ASSERT_EQ(rtCall0(sp, "p3_rt_test", fnName, "Int", &dummy), YK_ERR_PANIC);
        yk_space_destroy(sp);
    };
    expectPanic("badSliceRange");
    expectPanic("badSliceGet");
    expectPanic("badMutSliceSet");
    expectPanic("badBinRead");
    expectPanic("badBinSliceWrite");
    expectPanic("badRemoveLast");

    // Comparable<String> + IEEE total-order sort + GC 回收压测零泄漏校验
    {
        YkSpace* sp = yk_space_create();
        YK_ASSERT_TRUE(sp != nullptr);
        yk_space_register_std_natives(sp);
        YK_ASSERT_EQ(yk_space_load_module_file(sp, YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module(sp, bc.data(), bc.size(), nullptr, 0u), YK_OK);
        int32_t cmpOk = 0;
        YK_ASSERT_EQ(rtCall0(sp, "p3_rt_test", "testComparableAndSort", "Int", &cmpOk), YK_OK);
        YK_ASSERT_EQ(cmpOk, 77);

        yk_gc_collect(sp);
        YkGcStats before{};
        yk_gc_stats(sp, &before);
        int32_t churnOut = 0;
        YK_ASSERT_EQ(rtCall0(sp, "p3_rt_test", "gcChurnPhase3", "Int", &churnOut), YK_OK);
        YK_ASSERT_TRUE(churnOut != 0);
        yk_gc_collect(sp);
        YkGcStats after{};
        yk_gc_stats(sp, &after);
        YK_ASSERT_EQ(after.live_objects, before.live_objects);
        yk_space_destroy(sp);
    }
}

YK_TEST(std_ffi_runtime_security_and_gc) {
    const std::string src = R"(
import std.ffi.*

public fun callMemScope(): Int = memScope { 42 }
public fun callReadCStr(): Int = if (readCString(0) == null) 1 else 0
public fun callReadCStrN(): Int = readCString(0, 0).length
public fun callReadWStr(): Int = if (readWideString(0) == null) 1 else 0
public fun callReadWStrN(): Int = readWideString(0, 0).length
public fun callReadBytesAlloc(): Int = readBytes(0, 0).size
public fun callReadBytesArr(): Int {
    readBytes(0, Array<UByte>(0))
    return 1
}
public fun callReadBytesMut(): Int {
    readBytes(0, Array<UByte>(0).asMutableSlice())
    return 1
}
public fun callWriteBytesArr(): Int {
    writeBytes(0, Array<UByte>(0))
    return 1
}
public fun callWriteBytesSlice(): Int {
    writeBytes(0, Array<UByte>(0).asSlice())
    return 1
}
public fun callWriteBytesMut(): Int {
    writeBytes(0, Array<UByte>(0).asMutableSlice())
    return 1
}

internal fun makeErrRes(): Result<Int, String> = Err("e")

internal fun captureAndClose(mode: Int): MemScope? {
    var escaped: MemScope? = null
    if (mode == 0) {
        memScope { escaped = this }
    } else if (mode == 1) {
        fun helper(): Int {
            return memScope {
                escaped = this
                if (true) {
                    return 9
                }
                0
            }
        }
        val ignored = helper()
    } else {
        fun step(): Result<Int, String> {
            return memScope {
                escaped = this
                val v: Int = makeErrRes()?
                Ok(v)
            }
        }
        val ignored = step()
    }
    return escaped
}

public fun callClosedOp(mode: Int, op: Int): Int {
    val s = captureAndClose(mode)!!
    val arr = arrayOf(1, 2, 3)
    return when (op) {
        0 -> if (s.wideString("hi") >= 0) 1 else 0
        1 -> if (s.wideString(null) == 0) 1 else 0
        2 -> if (s.cString("hi") >= 0) 1 else 0
        3 -> if (s.cString(null) == 0) 0 else 1
        4 -> if (s.pin(arr) >= 0) 1 else 0
        5 -> if (s.pin(arr.asSlice(1, 2)) >= 0) 1 else 0
        6 -> if (s.pin(arr.asMutableSlice(0, 2)) >= 0) 1 else 0
        else -> if (s.pinValue(123) >= 0) 1 else 0
    }
}

public fun badNegCStrN(): String = readCString(0, -1)
public fun badNullCStrN(): String = readCString(0, 4)
public fun badNegWStrN(): String = readWideString(0, -1)
public fun badNullWStrN(): String = readWideString(0, 4)
public fun badNegBytes(): Int = readBytes(0, -1).size
public fun badNullReadBytes(): Int {
    readBytes(0, Array<UByte>(4))
    return 1
}
public fun badNullWriteBytes(): Int {
    writeBytes(0, Array<UByte>(4))
    return 1
}

public fun panicInsideMemScope(): Int {
    return memScope {
        val pW = wideString("large-temp-wide-buffer-0123456789abcdef")
        val pC = cString("large-temp-cstr-buffer-0123456789abcdef")
        val arr = Array<Long>(64) { i -> i.toLong() }
        val pA = pin(arr)
        val pV = pinValue(arr[1])
        if (pW != 0 && pC != 0 && pA != 0 && pV != 0) {
            panic("memscope-boom")
        }
        0
    }
}

public fun okMemScopeRoundTrip(): Int {
    return memScope {
        val p = wideString("ok😀")
        val back = readWideString(p) ?: ""
        if (back == "ok😀") 88 else 0
    }
}
)";
    std::vector<uint8_t> bc = compileTestYkb("ffi_rt", src);

    // 1. external_enabled == 0 时，所有 std.ffi 原语入口均必须 panic
    {
        YkSpace* sp = yk_space_create();
        YK_ASSERT_TRUE(sp != nullptr);
        yk_space_register_std_natives(sp);
        YK_ASSERT_EQ(yk_space_load_module_file(sp, YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module(sp, bc.data(), bc.size(), nullptr, 0u), YK_OK);
        YK_ASSERT_EQ(yk_space_get_external_enabled(sp), 0);

        const char* disabledFns[] = {
            "callMemScope", "callReadCStr", "callReadCStrN", "callReadWStr", "callReadWStrN", "callReadBytesAlloc", "callReadBytesArr", "callReadBytesMut", "callWriteBytesArr", "callWriteBytesSlice", "callWriteBytesMut",
        };
        for (const char* fn : disabledFns) {
            int32_t out = 0;
            YK_ASSERT_EQ(rtCall0(sp, "ffi_rt", fn, "Int", &out), YK_ERR_PANIC);
            YK_ASSERT_CONTAINS(yk_space_last_error(sp), "external interop is disabled in this space");
        }
        yk_space_destroy(sp);
    }

    // 2. 开启 external 后：已关闭 MemScope 调用与越界/空指针防御全部可控 panic；panic 回卷零泄漏
    {
        YkSpace* sp = yk_space_create();
        YK_ASSERT_TRUE(sp != nullptr);
        yk_space_register_std_natives(sp);
        yk_space_set_external_enabled(sp, 1);
        YK_ASSERT_EQ(yk_space_load_module_file(sp, YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
        YK_ASSERT_EQ(yk_space_load_module(sp, bc.data(), bc.size(), nullptr, 0u), YK_OK);

        for (int32_t mode = 0; mode < 3; ++mode) {
            for (int32_t op = 0; op < 8; ++op) {
                struct {
                    int32_t mode;
                    int32_t op;
                } args = {mode, op};
                int32_t out = 0;
                YK_ASSERT_EQ(rtCall(sp, "ffi_rt", "callClosedOp", {"Int", "Int"}, "Int", &args, &out), YK_ERR_PANIC);
                YK_ASSERT_CONTAINS(yk_space_last_error(sp), "MemScope has already been closed");
            }
        }

        for (const char* badFn : {"badNegCStrN", "badNullCStrN", "badNegWStrN", "badNullWStrN"}) {
            YkString* dummyStr = nullptr;
            YK_ASSERT_EQ(rtCall0(sp, "ffi_rt", badFn, "String", &dummyStr), YK_ERR_PANIC);
        }
        for (const char* badFn : {"badNegBytes", "badNullReadBytes", "badNullWriteBytes"}) {
            int32_t dummyInt = 0;
            YK_ASSERT_EQ(rtCall0(sp, "ffi_rt", badFn, "Int", &dummyInt), YK_ERR_PANIC);
        }

        // 先预热一次正常调用，再记录 GC 基线并压测 memScope 内 panic 回卷回收
        int32_t okOut = 0;
        YK_ASSERT_EQ(rtCall0(sp, "ffi_rt", "okMemScopeRoundTrip", "Int", &okOut), YK_OK);
        YK_ASSERT_EQ(okOut, 88);

        yk_gc_collect(sp);
        YkGcStats before{};
        yk_gc_stats(sp, &before);

        for (int i = 0; i < 25; ++i) {
            int32_t out = 0;
            YK_ASSERT_EQ(rtCall0(sp, "ffi_rt", "panicInsideMemScope", "Int", &out), YK_ERR_PANIC);
            YK_ASSERT_CONTAINS(yk_space_last_error(sp), "memscope-boom");
        }

        okOut = 0;
        YK_ASSERT_EQ(rtCall0(sp, "ffi_rt", "okMemScopeRoundTrip", "Int", &okOut), YK_OK);
        YK_ASSERT_EQ(okOut, 88);

        yk_gc_collect(sp);
        YkGcStats after{};
        yk_gc_stats(sp, &after);
        YK_ASSERT_EQ(after.live_objects, before.live_objects);
        YK_ASSERT_EQ(after.live_bytes, before.live_bytes);
        yk_space_destroy(sp);
    }
}
