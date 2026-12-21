#include "batch5_thread_bind_tests.h"

#include "yaniko/bind.hpp"
#include "yaniko/compiler.h"
#include "yaniko/runtime.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

int g_failures = 0;

#define B5_EXPECT(cond, label)                                                                                                                                                                                                                 \
    do {                                                                                                                                                                                                                                       \
        if (!(cond)) {                                                                                                                                                                                                                         \
            ++g_failures;                                                                                                                                                                                                                      \
            std::cerr << "[batch5] FAIL " << (label) << " (line " << __LINE__ << "): " << #cond << "\n";                                                                                                                                       \
        }                                                                                                                                                                                                                                      \
    } while (false)

#define B5_REQUIRE(cond)                                                                                                                                                                                                                       \
    do {                                                                                                                                                                                                                                       \
        if (!(cond)) {                                                                                                                                                                                                                         \
            std::cerr << "[batch5] REQUIRE FAILED at line " << __LINE__ << ": " << #cond << "\n";                                                                                                                                              \
            std::exit(1);                                                                                                                                                                                                                      \
        }                                                                                                                                                                                                                                      \
    } while (false)

std::vector<uint8_t> compileVm(const std::string& modName, const std::string& src) {
    std::string filePath = modName + ".yk";
    YkCompileOptions opts{};
    opts.module_name = modName.c_str();
    opts.file_path = filePath.c_str();
    opts.source_utf8 = src.data();
    opts.source_len = src.size();
    opts.mode = YK_COMPILE_BYTECODE;
    opts.arch = YK_ARCH_X64;
    YkCompileResult* res = yk_compile(&opts);
    B5_REQUIRE(res != nullptr);
    if (!yk_compile_succeeded(res)) {
        for (size_t i = 0; i < yk_compile_diag_count(res); ++i) {
            std::cerr << "compile diag: " << yk_compile_diag_at(res, i)->message << "\n";
        }
        B5_REQUIRE(false);
    }
    size_t sz = 0;
    const uint8_t* ptr = yk_compile_output_bytes(res, &sz);
    std::vector<uint8_t> out(ptr, ptr + sz);
    yk_compile_result_destroy(res);
    return out;
}

YkSpace* newVmSpace() {
    YkSpace* sp = yk_space_create();
    B5_REQUIRE(yk_space_register_std_natives(sp) == YK_OK);
    B5_REQUIRE(yk_space_load_module_file(sp, YK_STD_YKB_PATH, nullptr, 0u) == YK_OK);
    return sp;
}

int32_t callInt(YkSpace* sp, const char* mod, const char* fn) {
    const YkHostFuncSig sig{0u, 0u, nullptr, "Int"};
    int32_t v = -1;
    return yk_space_call(sp, mod, fn, &sig, nullptr, &v) == YK_OK ? v : -1000;
}

void nativeOne(YkSpace*, void*, void* ret) {
    int32_t v = 1;
    std::memcpy(ret, &v, sizeof(v));
}

void nativeTwo(YkSpace*, void*, void* ret) {
    int32_t v = 2;
    std::memcpy(ret, &v, sizeof(v));
}

void nativeExValue(YkSpace*, void* userData, void*, void* ret) {
    int32_t v = *static_cast<int32_t*>(userData);
    std::memcpy(ret, &v, sizeof(v));
}

std::atomic<int> g_cleanups{0};

void countCleanup(void*) {
    ++g_cleanups;
}

std::atomic<int> g_finalized{0};

void countFinalizer(void*) {
    ++g_finalized;
}

void hostClosureFn(YkSpace*, void*, const void* const*, uint32_t, void*, void*) {}

// R08：固定线程后，工作线程对全部修改类公开入口均被拒绝且不改写 last_error 与任何空间状态
void runR08ThreadGate() {
    std::string label = "R08 gate";
    YkSpace* sp = newVmSpace();
    const YkHostFuncSig intSig{0u, 0u, nullptr, "Int"};
    B5_REQUIRE(yk_space_bind_native(sp, "b5.fn", nativeOne, &intSig) == YK_OK);
    int32_t seed = 5;
    B5_REQUIRE(yk_space_provide_val(sp, "b5.seed", "Int", &seed, sizeof(seed)) == YK_OK);
    YkNativeHandle* kept = yk_native_handle_new(sp, 77u, &seed, countFinalizer);
    B5_REQUIRE(kept != nullptr);
    B5_REQUIRE(yk_root_add(sp, kept) == YK_OK);
    int32_t rootVal = 3;
    YkValueRoot* vroot = nullptr;
    B5_REQUIRE(yk_value_root_create(sp, "Int", &rootVal, &vroot) == YK_OK);
    B5_REQUIRE(yk_space_pin_current_thread(sp) == YK_OK);
    yk_space_hot_replace_module(sp, nullptr, 0u);
    const std::string errBefore = yk_space_last_error(sp);
    YkGcStats statsBefore{};
    yk_gc_stats(sp, &statsBefore);
    const uint32_t framesBefore = yk_space_get_vm_max_frames(sp);
    const int stressBefore = yk_space_get_gc_stress(sp);
    auto modBytes = compileVm("b5_gate", "namespace b5_gate\n\n@Native(\"b5.fn\")\nfun fn(): Int\n\n@Native(\"b5.seed\")\nval seed: Int\n\npublic fun read(): Int = fn() * 100 + seed\n");

    std::vector<std::pair<std::string, bool>> results;
    std::thread worker([&] {
        auto deny = [&](const char* what, bool denied) { results.emplace_back(what, denied); };
        int32_t nine = 9;
        g_cleanups = 0;
        deny("bind_native", yk_space_bind_native(sp, "b5.fn", nativeTwo, &intSig) == YK_ERR_DENIED);
        deny("bind_native_ex", yk_space_bind_native_ex(sp, "b5.fn", nativeExValue, &nine, countCleanup, &intSig) == YK_ERR_DENIED && g_cleanups == 1);
        deny("provide_val", yk_space_provide_val(sp, "b5.seed", "Int", &nine, sizeof(nine)) == YK_ERR_DENIED);
        deny("provide_ref", yk_space_provide_ref(sp, "b5.ref", "String", nullptr) == YK_ERR_DENIED);
        deny("provide_construct", yk_space_provide_construct(sp, "b5.ctor", "b5_gate.Missing", 0u, nullptr) == YK_ERR_DENIED);
        YkHostTypeSpec spec{};
        spec.qualified_name = "b5_gate.T";
        deny("bind_type", yk_space_bind_type(sp, &spec) == YK_ERR_DENIED);
        deny("register_std_natives", yk_space_register_std_natives(sp) == YK_ERR_DENIED);
        deny("set_external_enabled", yk_space_set_external_enabled(sp, 1) == YK_ERR_DENIED);
        deny("add_external_search_dir", yk_space_add_external_search_dir(sp, "C:\\") == YK_ERR_DENIED);
        deny("set_panic_hook", yk_space_set_panic_hook(sp, nullptr, nullptr) == YK_ERR_DENIED);
        deny("set_vm_max_frames", yk_space_set_vm_max_frames(sp, 7u) == YK_ERR_DENIED);
        deny("set_gc_stress", yk_space_set_gc_stress(sp, stressBefore == 0 ? 1 : 0) == YK_ERR_DENIED);
        deny("root_remove", yk_root_remove(sp, kept) == YK_ERR_DENIED);
        deny("root_add", yk_root_add(sp, kept) == YK_ERR_DENIED);
        deny("gc_collect", yk_gc_collect(sp) == YK_ERR_DENIED);
        deny("gc_step", yk_gc_step(sp, 1u) == -1);
        deny("string_new", yk_string_new(sp, "x", 1u) == nullptr);
        deny("byte_array_new", yk_byte_array_new(sp, nullptr, 4) == nullptr);
        YkArray* arr = nullptr;
        deny("array_new_values", yk_array_new_values(sp, "Int", 2, nullptr, &arr) == YK_ERR_DENIED);
        deny("native_handle_new", yk_native_handle_new(sp, 1u, &nine, nullptr) == nullptr);
        YkValueRoot* other = nullptr;
        deny("value_root_create", yk_value_root_create(sp, "Int", &nine, &other) == YK_ERR_DENIED);
        deny("value_root_set", yk_value_root_set(vroot, &nine) == YK_ERR_DENIED);
        deny("value_root_destroy", yk_value_root_destroy(vroot) == YK_ERR_DENIED);
        YkClosure* clo = nullptr;
        deny("closure_from_host", yk_closure_from_host(sp, &intSig, hostClosureFn, nullptr, nullptr, 0u, nullptr, &clo) == YK_ERR_DENIED);
        deny("load_module", yk_space_load_module(sp, modBytes.data(), modBytes.size(), nullptr, 0u) == YK_ERR_DENIED);
        deny("hot_replace", yk_space_hot_replace_module(sp, modBytes.data(), modBytes.size()) == YK_ERR_DENIED);
        int32_t out = 0;
        deny("call", yk_space_call(sp, "std", "missing", &intSig, nullptr, &out) == YK_ERR_DENIED);
        deny("set_host_context", yk_space_set_host_context(sp, &nine, &nine, countCleanup) == YK_ERR_DENIED);
        deny("destroy", yk_space_destroy(sp) == YK_ERR_DENIED);
        deny("unpin", yk_space_unpin_thread(sp) == YK_ERR_DENIED);
        deny("pin", yk_space_pin_current_thread(sp) == YK_ERR_DENIED);
    });
    worker.join();
    for (const auto& [what, ok] : results) {
        B5_EXPECT(ok, label + " worker " + what + " denied");
    }
    B5_EXPECT(std::string(yk_space_last_error(sp)) == errBefore, label + " last_error untouched by denied worker");
    B5_EXPECT(yk_space_get_external_enabled(sp) == 0 && yk_space_get_vm_max_frames(sp) == framesBefore && yk_space_get_gc_stress(sp) == stressBefore, label + " configuration unchanged");
    YkGcStats statsAfter{};
    yk_gc_stats(sp, &statsAfter);
    B5_EXPECT(statsAfter.gc_count == statsBefore.gc_count, label + " denied gc did not run");
    B5_EXPECT(*static_cast<const int32_t*>(yk_value_root_get(vroot)) == 3, label + " value root unchanged");
    B5_REQUIRE(yk_space_load_module(sp, modBytes.data(), modBytes.size(), nullptr, 0u) == YK_OK);
    B5_EXPECT(callInt(sp, "b5_gate", "read") == 105, label + " bindings and providers unchanged");
    B5_EXPECT(yk_gc_collect(sp) == YK_OK && g_finalized == 0, label + " explicit root kept");
    B5_EXPECT(yk_value_root_destroy(vroot) == YK_OK, label + " owner destroys value root");
    B5_EXPECT(yk_root_remove(sp, kept) == YK_OK, label + " owner removes root");

    B5_EXPECT(yk_space_unpin_thread(sp) == YK_OK, label + " owner unpins");
    YkStatus migrated = YK_ERR_DENIED;
    std::thread mover([&] { migrated = yk_space_bind_native(sp, "b5.other", nativeTwo, &intSig); });
    mover.join();
    B5_EXPECT(migrated == YK_OK, label + " idle migration after unpin");
    B5_EXPECT(yk_space_destroy(sp) == YK_OK, label + " destroy");
}

// R09：C++ 动态宿主类型映射归属空间，描述符构造、失败注册、其他空间重绑与销毁互不影响，同空间多重映射需显式消歧
struct Pair {
    int32_t x;
    int32_t y;
};

const char* const kPairSrc = "\npublic struct Duo(public val x: Int, public val y: Int)\npublic fun sum(p: Duo): Int = p.x * 10 + p.y\n";

int32_t pairSum(YkSpace* sp, const char* mod, Pair p, YkStatus* outSt) {
    int32_t out = -1;
    try {
        *outSt = yk::call_module_fn<int32_t>(sp, mod, "sum", &out, p);
    } catch (const yk::HostError& e) {
        *outSt = e.status();
    }
    return out;
}

void runR09SpaceTypeMapping() {
    std::string label = "R09 type mapping";
    YkSpace* a = newVmSpace();
    YkSpace* b = newVmSpace();
    auto first = compileVm("first", std::string("namespace first\n") + kPairSrc);
    auto second = compileVm("second", std::string("namespace second\n") + kPairSrc);
    B5_REQUIRE(yk_space_load_module(a, first.data(), first.size(), nullptr, 0u) == YK_OK);
    B5_REQUIRE(yk_space_load_module(b, second.data(), second.size(), nullptr, 0u) == YK_OK);

    auto descA = yk::structure<Pair>("first.Duo").field("x", &Pair::x).field("y", &Pair::y);
    auto descB = yk::structure<Pair>("second.Duo").field("x", &Pair::x).field("y", &Pair::y);
    YkStatus st = YK_OK;
    pairSum(a, "first", Pair{1, 2}, &st);
    B5_EXPECT(st == YK_ERR_INVALID_ARG, label + " descriptor construction alone registers nothing");

    B5_EXPECT(descA.bind_to(a) == YK_OK, label + " bind first.Duo in A");
    auto badDesc = yk::structure<Pair>("Duo").field("x", &Pair::x).field("y", &Pair::y);
    B5_EXPECT(badDesc.bind_to(b) != YK_OK, label + " registration without module prefix rejected in B");
    pairSum(b, "second", Pair{1, 2}, &st);
    B5_EXPECT(st == YK_ERR_INVALID_ARG, label + " failed registration does not map the type in B");
    B5_EXPECT(descB.bind_to(b) == YK_OK, label + " bind second.Duo in B");
    B5_EXPECT(pairSum(a, "first", Pair{1, 2}, &st) == 12 && st == YK_OK, label + " A keeps first.Duo after B registered second.Duo");
    B5_EXPECT(pairSum(b, "second", Pair{3, 4}, &st) == 34 && st == YK_OK, label + " B uses second.Duo");

    std::atomic<int> parallelOk{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([&, i] {
            const char* mod = (i % 2 == 0) ? "first" : "second";
            YkSpace* sp = newVmSpace();
            auto bytes = compileVm(mod, std::string("namespace ") + mod + "\n" + kPairSrc);
            if (yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u) != YK_OK) {
                return;
            }
            auto d = yk::structure<Pair>(std::string(mod) + ".Duo").field("x", &Pair::x).field("y", &Pair::y);
            bool ok = d.bind_to(sp) == YK_OK;
            for (int k = 0; ok && k < 50; ++k) {
                YkStatus s = YK_OK;
                ok = pairSum(sp, mod, Pair{k, 1}, &s) == k * 10 + 1 && s == YK_OK;
            }
            yk_space_destroy(sp);
            if (ok) {
                ++parallelOk;
            }
        });
    }
    for (auto& t : threads) {
        t.join();
    }
    B5_EXPECT(parallelOk == 4, label + " parallel registration in separate spaces");

    yk_space_destroy(b);
    B5_EXPECT(pairSum(a, "first", Pair{5, 6}, &st) == 56 && st == YK_OK, label + " destroying B leaves A mapping intact");

    auto alias = compileVm("firstb", std::string("namespace firstb\n") + kPairSrc);
    B5_REQUIRE(yk_space_load_module(a, alias.data(), alias.size(), nullptr, 0u) == YK_OK);
    auto descAlias = yk::structure<Pair>("firstb.Duo").field("x", &Pair::x).field("y", &Pair::y);
    B5_EXPECT(descAlias.bind_to(a) == YK_OK, label + " second mapping of the same C++ type in A");
    pairSum(a, "first", Pair{1, 2}, &st);
    B5_EXPECT(st == YK_ERR_INVALID_ARG, label + " ambiguous inferred mapping rejected");
    const char* params[1] = {"first.Duo"};
    const YkHostFuncSig explicitSig{0u, 1u, params, "Int"};
    Pair p{7, 8};
    int32_t out = 0;
    B5_EXPECT(yk_space_call(a, "first", "sum", &explicitSig, &p, &out) == YK_OK && out == 78, label + " explicit type name disambiguates");
    yk_space_destroy(a);
}

// R13：运行期函数指针绑定不占静态槽，超过 64 个同签名函数、失败、重绑、多空间与反复销毁均正确
template <int N> int32_t numberedFn() {
    return N * 3 + 1;
}

template <int... Ns> std::vector<int32_t (*)()> numberedTable(std::integer_sequence<int, Ns...>) {
    return {&numberedFn<Ns>...};
}

void runR13RuntimeFnPtr() {
    std::string label = "R13 fn ptr";
    constexpr int kCount = 80;
    auto table = numberedTable(std::make_integer_sequence<int, kCount>{});
    std::string src = "namespace b5_many\n\n";
    std::string body = "public fun total(): Int = 0";
    for (int i = 0; i < kCount; ++i) {
        src += "@Native(\"b5.n" + std::to_string(i) + "\")\nfun n" + std::to_string(i) + "(): Int\n";
        body += " + n" + std::to_string(i) + "() * " + std::to_string(i + 1);
    }
    src += body + "\npublic fun first(): Int = n0()\npublic fun last(): Int = n" + std::to_string(kCount - 1) + "()\n";
    auto bytes = compileVm("b5_many", src);
    int32_t expected = 0;
    for (int i = 0; i < kCount; ++i) {
        expected += (i * 3 + 1) * (i + 1);
    }
    for (int round = 0; round < 3; ++round) {
        yk::Space space;
        B5_REQUIRE(space.load_module_file(YK_STD_YKB_PATH) == YK_OK);
        bool allBound = true;
        for (int i = 0; i < kCount; ++i) {
            allBound = allBound && space.bind(("b5.n" + std::to_string(i)).c_str(), table[static_cast<size_t>(i)]) == YK_OK;
        }
        B5_EXPECT(allBound, label + " more than 64 distinct pointers of one signature bind");
        B5_EXPECT(space.load_module(bytes.data(), bytes.size()) == YK_OK, label + " module binds all natives");
        B5_EXPECT(callInt(space, "b5_many", "total") == expected && callInt(space, "b5_many", "last") == (kCount - 1) * 3 + 1, label + " each pointer dispatches to itself");
        int32_t (*nullFn)() = nullptr;
        B5_EXPECT(space.bind("b5.null", nullFn) == YK_ERR_INVALID_ARG, label + " null pointer rejected");
        B5_EXPECT(space.bind("b5.n0", table[5]) == YK_OK && callInt(space, "b5_many", "first") == 1, label + " rebind keeps loaded module binding");
    }
    yk::Space other;
    B5_REQUIRE(other.load_module_file(YK_STD_YKB_PATH) == YK_OK);
    for (int i = 0; i < kCount; ++i) {
        B5_REQUIRE(other.bind(("b5.n" + std::to_string(i)).c_str(), table[static_cast<size_t>(kCount - 1 - i)]) == YK_OK);
    }
    B5_EXPECT(other.load_module(bytes.data(), bytes.size()) == YK_OK && callInt(other, "b5_many", "first") == (kCount - 1) * 3 + 1, label + " another space binds independently");
}

// R13：纯 C11 带载荷原生函数的引用计数生命周期
void runR13PayloadLifetime() {
    std::string label = "R13 payload";
    const YkHostFuncSig intSig{0u, 0u, nullptr, "Int"};
    const YkHostFuncSig badSig{0u, 0u, nullptr, ""};
    int32_t v1 = 11;
    int32_t v2 = 22;
    g_cleanups = 0;
    YkSpace* sp = newVmSpace();
    B5_EXPECT(yk_space_bind_native_ex(sp, "b5.payload", nativeExValue, &v1, countCleanup, &badSig) == YK_ERR_INVALID_ARG && g_cleanups == 1, label + " failed registration cleans up immediately");
    B5_REQUIRE(yk_space_bind_native_ex(sp, "b5.payload", nativeExValue, &v1, countCleanup, &intSig) == YK_OK);
    auto bytes = compileVm("b5_payload", "namespace b5_payload\n\n@Native(\"b5.payload\")\nfun p(): Int\n\npublic fun read(): Int = p()\n");
    B5_REQUIRE(yk_space_load_module(sp, bytes.data(), bytes.size(), nullptr, 0u) == YK_OK);
    B5_EXPECT(callInt(sp, "b5_payload", "read") == 11, label + " payload reaches native");
    B5_REQUIRE(yk_space_bind_native_ex(sp, "b5.payload", nativeExValue, &v2, countCleanup, &intSig) == YK_OK);
    B5_EXPECT(g_cleanups == 1 && callInt(sp, "b5_payload", "read") == 11, label + " rebind keeps payload of loaded module alive");
    B5_REQUIRE(yk_space_bind_native_ex(sp, "b5.payload", nativeExValue, &v1, countCleanup, &intSig) == YK_OK);
    B5_EXPECT(g_cleanups == 2, label + " unreferenced replaced payload released immediately");
    B5_EXPECT(yk_space_destroy(sp) == YK_OK && g_cleanups == 4, label + " destroy releases module and registry payloads");
}

} // namespace

int runBatch5R08R09R13RegressionTests() {
    g_failures = 0;
    runR08ThreadGate();
    runR09SpaceTypeMapping();
    runR13RuntimeFnPtr();
    runR13PayloadLifetime();
    std::cerr << "[batch5] R08/R09/R13 regression failures: " << g_failures << "\n";
    return g_failures;
}
