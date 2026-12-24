#include "host_support.hpp"
#include "host_groups.h"

#include "yaniko/bind.h"
#include "yaniko/bind.hpp"

#include <atomic>
#include <functional>
#include <thread>

/* S05：线程门禁先于参数检查、对象级入口的空间归属、RAII 包装不吞失败、宿主 cleanup 期间统一拒绝重入 */

namespace {

std::atomic<int> g_finalized{0};

void countFinalizer(void*) {
    ++g_finalized;
}

void runOnWorker(const std::function<void()>& fn) {
    std::thread t(fn);
    t.join();
}

// S05(a)：对象不能登记为另一空间的 GC 根，复合值根与提供项同理
void runForeignObjectOwnership() {
    std::string label = "S05a foreign object";
    YkSpace* a = hosttest::newVmSpace();
    YkSpace* b = hosttest::newVmSpace();
    int payload = 1;
    YkNativeHandle* h = yk_native_handle_new(a, 11u, &payload, nullptr);
    HOST_REQUIRE(h != nullptr);
    HOST_REQUIRE(yk_root_add(a, h) == YK_OK);
    YkString* str = yk_string_from_cstr(a, "owned-by-a");
    HOST_REQUIRE(str != nullptr);
    HOST_REQUIRE(yk_root_add(a, str) == YK_OK);

    YkStatus st = yk_root_add(b, h);
    HOST_EXPECT(st == YK_ERR_INVALID_ARG, label + " NativeHandle of A rejected as root of B");
    if (st == YK_OK) {
        (void)yk_root_remove(b, h);
    }
    st = yk_root_add(b, str);
    HOST_EXPECT(st == YK_ERR_INVALID_ARG, label + " String of A rejected as root of B");
    if (st == YK_OK) {
        (void)yk_root_remove(b, str);
    }
    HOST_EXPECT(yk_root_remove(b, h) == YK_ERR_INVALID_ARG, label + " removing a foreign object from B rejected");
    int local = 3;
    st = yk_root_add(b, &local);
    HOST_EXPECT(st == YK_ERR_INVALID_ARG, label + " non-GC pointer rejected as root");

    void* got = nullptr;
    HOST_EXPECT(yk_native_handle_get(b, h, 11u, &got) == YK_ERR_INVALID_ARG && got == nullptr, label + " get through foreign space rejected");
    HOST_EXPECT(yk_native_handle_take(b, h, 11u, &got) == YK_ERR_INVALID_ARG && got == nullptr, label + " take through foreign space rejected");
    HOST_EXPECT(yk_native_handle_get(a, h, 11u, &got) == YK_OK && got == &payload, label + " owner still holds pointer");

    HOST_REQUIRE(yk_root_remove(a, h) == YK_OK);
    HOST_REQUIRE(yk_root_remove(a, str) == YK_OK);
    HOST_REQUIRE(yk_space_destroy(b) == YK_OK);
    HOST_REQUIRE(yk_space_destroy(a) == YK_OK);
}

// S05(b)：固定空间的 NativeHandle 不能被其他线程借用或夺取
void runPinnedNativeHandle() {
    std::string label = "S05b pinned NativeHandle";
    YkSpace* a = hosttest::newVmSpace();
    int payload = 2;
    g_finalized = 0;
    YkNativeHandle* h = yk_native_handle_new(a, 21u, &payload, countFinalizer);
    HOST_REQUIRE(h != nullptr);
    HOST_REQUIRE(yk_root_add(a, h) == YK_OK);
    HOST_REQUIRE(yk_space_pin_current_thread(a) == YK_OK);
    std::string before = hosttest::lastError(a);
    YkStatus takeSt = YK_OK;
    YkStatus getSt = YK_OK;
    YkStatus tagSt = YK_OK;
    void* taken = &payload;
    void* got = &payload;
    uint64_t tag = 7u;
    runOnWorker([&] {
        takeSt = yk_native_handle_take(a, h, 21u, &taken);
        getSt = yk_native_handle_get(a, h, 21u, &got);
        tagSt = yk_native_handle_tag(a, h, &tag);
    });
    HOST_EXPECT(takeSt == YK_ERR_DENIED && taken == nullptr, label + " take denied");
    HOST_EXPECT(getSt == YK_ERR_DENIED && got == nullptr, label + " get denied");
    HOST_EXPECT(tagSt == YK_ERR_DENIED && tag == 0u, label + " tag denied");
    HOST_EXPECT(hosttest::lastError(a) == before, label + " last_error untouched");
    void* still = nullptr;
    HOST_EXPECT(yk_native_handle_get(a, h, 21u, &still) == YK_OK && still == &payload, label + " owner still has handle");
    HOST_EXPECT(yk_native_handle_get(a, h, 22u, &still) == YK_ERR_INVALID_ARG && still == nullptr, label + " wrong tag rejected");
    HOST_REQUIRE(yk_root_remove(a, h) == YK_OK);
    HOST_REQUIRE(yk_gc_collect(a) == YK_OK);
    HOST_EXPECT(g_finalized.load() == 1, label + " finalizer ran exactly once after release");
    HOST_REQUIRE(yk_space_destroy(a) == YK_OK);
}

void nativeNoop(YkSpace*, void*, void*) {}

void nativeExNoop(YkSpace*, void*, void*, void*) {}

void hostFnNoop(YkSpace*, void*, const void* const*, uint32_t, void*, void*) {}

// S05(c)：非所属线程以非法参数调用全部入口，一律先被门禁拒绝，不改写 last_error
void runGateBeforeArguments() {
    std::string label = "S05c gate before arguments";
    YkSpace* sp = hosttest::newVmSpace();
    YkSpace* other = hosttest::newVmSpace();
    HOST_REQUIRE(hosttest::loadVm(sp, "host_gate", "public fun read(): Int = 5\n") == YK_OK);
    HOST_REQUIRE(yk_space_hot_replace_modules(sp, nullptr, 0u) == YK_ERR_INVALID_ARG);
    std::string marker = hosttest::lastError(sp);
    HOST_REQUIRE(!marker.empty());
    HOST_REQUIRE(yk_space_pin_current_thread(sp) == YK_OK);

    struct Probe {
        const char* name;
        std::function<YkStatus()> fn;
    };
    std::vector<Probe> probes = {
        {"hot_replace_module", [&] { return yk_space_hot_replace_module(sp, nullptr, 0u); }},
        {"hot_replace_modules", [&] { return yk_space_hot_replace_modules(sp, nullptr, 0u); }},
        {"load_module", [&] { return yk_space_load_module(sp, nullptr, 0u, nullptr, 0u); }},
        {"load_module_file", [&] { return yk_space_load_module_file(sp, nullptr, nullptr, 0u); }},
        {"load_yklib", [&] { return yk_space_load_yklib(sp, nullptr, 0u, 0, nullptr, 0u); }},
        {"load_yklib_file", [&] { return yk_space_load_yklib_file(sp, nullptr, 0, nullptr, 0u); }},
        {"register_std_natives", [&] { return yk_space_register_std_natives(sp); }},
        {"bind_type", [&] { return yk_space_bind_type(sp, nullptr); }},
        {"bind_native", [&] { return yk_space_bind_native(sp, nullptr, nativeNoop, nullptr); }},
        {"bind_native_ex", [&] { return yk_space_bind_native_ex(sp, nullptr, nativeExNoop, nullptr, nullptr, nullptr); }},
        {"set_host_context", [&] { return yk_space_set_host_context(sp, nullptr, nullptr, nullptr); }},
        {"provide_val", [&] { return yk_space_provide_val(sp, nullptr, nullptr, nullptr, 0u); }},
        {"provide_ref", [&] { return yk_space_provide_ref(sp, nullptr, nullptr, nullptr); }},
        {"provide_construct", [&] { return yk_space_provide_construct(sp, nullptr, nullptr, 0u, nullptr); }},
        {"add_external_search_dir", [&] { return yk_space_add_external_search_dir(sp, nullptr); }},
        {"set_external_enabled", [&] { return yk_space_set_external_enabled(sp, 1); }},
        {"set_panic_hook", [&] { return yk_space_set_panic_hook(sp, nullptr, nullptr); }},
        {"set_vm_max_frames", [&] { return yk_space_set_vm_max_frames(sp, 1u); }},
        {"set_gc_stress", [&] { return yk_space_set_gc_stress(sp, 1); }},
        {"gc_collect", [&] { return yk_gc_collect(sp); }},
        {"root_add", [&] { return yk_root_add(sp, nullptr); }},
        {"root_remove", [&] { return yk_root_remove(sp, nullptr); }},
        {"resolve_func", [&] { return yk_space_resolve_func(sp, nullptr, nullptr, nullptr, nullptr); }},
        {"func_handle_release", [&] { return yk_func_handle_release(sp, nullptr); }},
        {"func_handle_call", [&] { return yk_func_handle_call(sp, nullptr, nullptr, nullptr); }},
        {"call", [&] { return yk_space_call(sp, nullptr, nullptr, nullptr, nullptr, nullptr); }},
        {"unbind_call", [&] { return yk_space_unbind_call(sp, nullptr, nullptr, nullptr); }},
        {"call_main", [&] { return yk_space_call_main(sp, nullptr, nullptr); }},
        {"call_test_entry", [&] { return yk_space_call_test_entry(sp, nullptr, nullptr); }},
        {"closure_call", [&] { return yk_closure_call(sp, nullptr, nullptr, nullptr, nullptr); }},
        {"closure_from_host", [&] { return yk_closure_from_host(sp, nullptr, hostFnNoop, nullptr, nullptr, 0u, nullptr, nullptr); }},
        {"construct", [&] { return yk_space_construct(sp, nullptr, 0u, nullptr, nullptr, nullptr); }},
        {"get_prop", [&] { return yk_space_get_prop(sp, nullptr, nullptr, nullptr, nullptr, nullptr); }},
        {"set_prop", [&] { return yk_space_set_prop(sp, nullptr, nullptr, nullptr, nullptr, nullptr); }},
        {"call_method", [&] { return yk_space_call_method(sp, nullptr, nullptr, nullptr, 0u, nullptr, nullptr, nullptr, nullptr); }},
        {"array_new_values", [&] { return yk_array_new_values(sp, nullptr, -1, nullptr, nullptr); }},
        {"value_root_create", [&] { return yk_value_root_create(sp, nullptr, nullptr, nullptr); }},
        {"copy_value(src)", [&] { return yk_space_copy_value(sp, other, nullptr, nullptr, nullptr); }},
        {"native_handle_get", [&] { return yk_native_handle_get(sp, nullptr, 0u, nullptr); }},
        {"native_handle_take", [&] { return yk_native_handle_take(sp, nullptr, 0u, nullptr); }},
        {"native_handle_tag", [&] { return yk_native_handle_tag(sp, nullptr, nullptr); }},
        {"destroy", [&] { return yk_space_destroy(sp); }},
    };
    for (const auto& p : probes) {
        YkStatus st = YK_OK;
        runOnWorker([&] { st = p.fn(); });
        HOST_EXPECT(st == YK_ERR_DENIED, label + " " + p.name + " denied (got " + std::to_string(static_cast<int>(st)) + ")");
        HOST_EXPECT(hosttest::lastError(sp) == marker, label + " " + p.name + " keeps last_error");
    }
    void* ptrResult = &marker;
    int stepResult = 0;
    runOnWorker([&] {
        ptrResult = yk_byte_array_new(sp, nullptr, -1);
        stepResult = yk_gc_step(sp, 0u);
    });
    HOST_EXPECT(ptrResult == nullptr && stepResult == -1, label + " pointer and step entries denied");
    runOnWorker([&] { ptrResult = yk_native_handle_new(sp, 0u, nullptr, nullptr); });
    HOST_EXPECT(ptrResult == nullptr, label + " native_handle_new denied");
    runOnWorker([&] { ptrResult = const_cast<void*>(yk_array_data_ro(sp, nullptr, nullptr, nullptr)); });
    HOST_EXPECT(ptrResult == nullptr, label + " array_data_ro denied");
    runOnWorker([&] { ptrResult = yk_string_new(sp, nullptr, 0u); });
    HOST_EXPECT(ptrResult == nullptr, label + " string_new denied");
    HOST_EXPECT(hosttest::lastError(sp) == marker, label + " pointer entries keep last_error");
    HOST_EXPECT(hosttest::callInt(sp, "host_gate", "read") == 5, label + " space still usable by owner");
    HOST_REQUIRE(yk_space_destroy(other) == YK_OK);
    HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
}

// S05(d)：C++ RAII 包装不吞掉 C 入口的失败
void runSdkPropagatesFailures() {
    std::string label = "S05d SDK";
    YkSpace* sp = hosttest::newVmSpace();
    int payload = 4;
    g_finalized = 0;
    YkNativeHandle* h = yk_native_handle_new(sp, 31u, &payload, countFinalizer);
    HOST_REQUIRE(h != nullptr);
    HOST_REQUIRE(yk_space_pin_current_thread(sp) == YK_OK);
    yk::Rooted<YkNativeHandle*> root;
    YkStatus thrown = YK_OK;
    runOnWorker([&] {
        try {
            root = yk::Rooted<YkNativeHandle*>(sp, h);
        } catch (const yk::HostError& e) {
            thrown = e.status();
        }
    });
    HOST_EXPECT(thrown == YK_ERR_DENIED, label + " cross-thread Rooted throws DENIED");
    HOST_EXPECT(!static_cast<bool>(root), label + " failed Rooted stays empty");
    {
        yk::Rooted<YkNativeHandle*> ownerRoot(sp, h);
        HOST_REQUIRE(yk_gc_collect(sp) == YK_OK);
        HOST_EXPECT(g_finalized.load() == 0 && static_cast<bool>(ownerRoot), label + " owner Rooted keeps handle alive");
        YkStatus releaseSt = YK_OK;
        runOnWorker([&] { releaseSt = ownerRoot.release(); });
        HOST_EXPECT(releaseSt == YK_ERR_DENIED && static_cast<bool>(ownerRoot), label + " cross-thread release reported and keeps the root");
    }
    HOST_REQUIRE(yk_gc_collect(sp) == YK_OK);
    HOST_EXPECT(g_finalized.load() == 1, label + " handle collected after owner Rooted released");

    yk::SpaceRef ref(sp);
    YkStatus extSt = YK_OK;
    YkStatus gcSt = YK_OK;
    YkStatus stressSt = YK_OK;
    YkStatus hookSt = YK_OK;
    YkStatus framesSt = YK_OK;
    // GC 压力开关可能由 YK_GC_STRESS 环境变量预置：工作线程尝试翻转它，断言保持原值
    const int stressBefore = yk_space_get_gc_stress(sp);
    const uint32_t framesBefore = yk_space_get_vm_max_frames(sp);
    runOnWorker([&] {
        extSt = ref.set_external_enabled(true);
        gcSt = ref.collect_gc();
        stressSt = ref.set_gc_stress(stressBefore == 0);
        hookSt = ref.set_panic_hook(nullptr);
        framesSt = ref.set_vm_max_frames(8u);
    });
    HOST_EXPECT(extSt == YK_ERR_DENIED && gcSt == YK_ERR_DENIED && stressSt == YK_ERR_DENIED && hookSt == YK_ERR_DENIED && framesSt == YK_ERR_DENIED, label + " SpaceRef setters report DENIED");
    HOST_EXPECT(yk_space_get_external_enabled(sp) == 0 && yk_space_get_gc_stress(sp) == stressBefore && yk_space_get_vm_max_frames(sp) == framesBefore, label + " SpaceRef setters changed nothing");

    YkStatus cstrSt = YK_OK;
    runOnWorker([&] { cstrSt = yk_bind_set_prop_cstr(sp, "x.T", nullptr, "p", "v"); });
    HOST_EXPECT(cstrSt == YK_ERR_DENIED, label + " bind.h string helper reports DENIED");

    yk::ValueRoot<int32_t> vroot(sp, "Int", 7);
    YkStatus vrSt = YK_OK;
    runOnWorker([&] { vrSt = vroot.release(); });
    HOST_EXPECT(vrSt == YK_ERR_DENIED && static_cast<bool>(vroot) && *vroot.get() == 7, label + " cross-thread ValueRoot release reported");
    HOST_EXPECT(vroot.release() == YK_OK && !static_cast<bool>(vroot), label + " owner ValueRoot release");

    YkStatus destroySt = YK_OK;
    {
        yk::Space owned(sp);
        runOnWorker([&] { destroySt = owned.destroy(); });
        HOST_EXPECT(destroySt == YK_ERR_DENIED && static_cast<YkSpace*>(owned) == sp, label + " cross-thread Space destroy reported and keeps ownership");
        HOST_EXPECT(owned.destroy() == YK_OK && static_cast<YkSpace*>(owned) == nullptr, label + " owner Space destroy");
    }
}

struct CleanupProbe {
    YkSpace* space = nullptr;
    YkStatus external = YK_OK;
    YkStatus bind = YK_OK;
    YkStatus gc = YK_OK;
    YkStatus destroy = YK_OK;
    YkStatus rootRemove = YK_ERR_DENIED;
    void* rootObj = nullptr;
    int calls = 0;
};

void probeCleanup(void* data) {
    auto* p = static_cast<CleanupProbe*>(data);
    ++p->calls;
    const YkHostFuncSig sig{0u, 0u, nullptr, "Int"};
    p->external = yk_space_set_external_enabled(p->space, 1);
    p->bind = yk_space_bind_native(p->space, "cleanup.cleanup", nativeNoop, &sig);
    p->gc = yk_gc_collect(p->space);
    p->destroy = yk_space_destroy(p->space);
    if (p->rootObj != nullptr) {
        p->rootRemove = yk_root_remove(p->space, p->rootObj);
    }
}

// S05(e)：宿主上下文、带载荷原生绑定与宿主闭包的 cleanup 期间统一拒绝修改类重入，只允许释放显式根
void runCleanupReentry() {
    std::string label = "S05e cleanup reentry";
    {
        YkSpace* sp = hosttest::newVmSpace();
        static int key = 0;
        CleanupProbe replaced;
        replaced.space = sp;
        HOST_REQUIRE(yk_space_set_host_context(sp, &key, &replaced, probeCleanup) == YK_OK);
        HOST_REQUIRE(yk_space_set_host_context(sp, &key, nullptr, nullptr) == YK_OK);
        HOST_EXPECT(replaced.calls == 1, label + " context replacement runs cleanup");
        HOST_EXPECT(replaced.external == YK_ERR_DENIED && replaced.bind == YK_ERR_DENIED && replaced.gc == YK_ERR_DENIED && replaced.destroy == YK_ERR_DENIED, label + " context replacement cleanup denied");
        HOST_EXPECT(yk_space_get_external_enabled(sp) == 0, label + " external flag unchanged");
        CleanupProbe atDestroy;
        atDestroy.space = sp;
        HOST_REQUIRE(yk_space_set_host_context(sp, &key, &atDestroy, probeCleanup) == YK_OK);
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        HOST_EXPECT(atDestroy.calls == 1 && atDestroy.external == YK_ERR_DENIED && atDestroy.bind == YK_ERR_DENIED && atDestroy.destroy == YK_ERR_DENIED, label + " destroy-time context cleanup denied");
    }
    {
        YkSpace* sp = hosttest::newVmSpace();
        const YkHostFuncSig sig{0u, 0u, nullptr, "Int"};
        CleanupProbe payload;
        payload.space = sp;
        HOST_REQUIRE(yk_space_bind_native_ex(sp, "cleanup.payload", nativeExNoop, &payload, probeCleanup, &sig) == YK_OK);
        HOST_REQUIRE(yk_space_bind_native(sp, "cleanup.payload", nativeNoop, &sig) == YK_OK);
        HOST_EXPECT(payload.calls == 1 && payload.external == YK_ERR_DENIED && payload.bind == YK_ERR_DENIED && payload.gc == YK_ERR_DENIED, label + " native payload cleanup denied");
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
    {
        YkSpace* sp = hosttest::newVmSpace();
        const YkHostFuncSig sig{0u, 0u, nullptr, "Unit"};
        CleanupProbe closure;
        closure.space = sp;
        YkString* kept = yk_string_from_cstr(sp, "kept");
        HOST_REQUIRE(kept != nullptr && yk_root_add(sp, kept) == YK_OK);
        closure.rootObj = kept;
        YkClosure* c = nullptr;
        HOST_REQUIRE(yk_closure_from_host(sp, &sig, hostFnNoop, &closure, probeCleanup, 0u, nullptr, &c) == YK_OK);
        HOST_REQUIRE(yk_gc_collect(sp) == YK_OK);
        HOST_EXPECT(closure.calls == 1 && closure.external == YK_ERR_DENIED && closure.bind == YK_ERR_DENIED && closure.gc == YK_ERR_DENIED, label + " host closure cleanup denied");
        HOST_EXPECT(closure.rootRemove == YK_OK, label + " host closure cleanup may release explicit roots");
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
    }
}

struct HeldResources {
    YkSpace* space = nullptr;
    void* obj = nullptr;
    YkValueRoot* valueRoot = nullptr;
    YkFuncHandle* handle = nullptr;
    YkStatus rootRemove = YK_ERR_NOT_FOUND;
    YkStatus valueRootDestroy = YK_ERR_NOT_FOUND;
    YkStatus handleRelease = YK_ERR_NOT_FOUND;
    int calls = 0;
};

void releaseHeld(void* data) {
    auto* h = static_cast<HeldResources*>(data);
    ++h->calls;
    h->rootRemove = yk_root_remove(h->space, h->obj);
    h->valueRootDestroy = yk_value_root_destroy(h->valueRoot);
    h->handleRelease = yk_func_handle_release(h->space, h->handle);
}

// S05(e)：空间销毁时的宿主上下文与带载荷原生绑定 cleanup 仍可释放先前持有的显式根、复合值根与调用句柄
void runDestroyTimeRelease() {
    for (bool payload : {false, true}) {
        std::string label = std::string("S05e destroy-time ") + (payload ? "native payload" : "host context") + " cleanup releases resources";
        YkSpace* sp = hosttest::newVmSpace();
        HOST_REQUIRE(hosttest::loadVm(sp, "host_gd", "public fun read(): Int = 5\n") == YK_OK);
        HeldResources held;
        held.space = sp;
        held.obj = yk_string_from_cstr(sp, "held");
        HOST_REQUIRE(held.obj != nullptr && yk_root_add(sp, held.obj) == YK_OK);
        int32_t v = 7;
        HOST_REQUIRE(yk_value_root_create(sp, "Int", &v, &held.valueRoot) == YK_OK);
        const YkHostFuncSig sig{0u, 0u, nullptr, "Int"};
        HOST_REQUIRE(yk_space_resolve_func(sp, "host_gd", "read", &sig, &held.handle) == YK_OK);
        static int key = 0;
        if (payload) {
            HOST_REQUIRE(yk_space_bind_native_ex(sp, "host_gd.held", nativeExNoop, &held, releaseHeld, &sig) == YK_OK);
        } else {
            HOST_REQUIRE(yk_space_set_host_context(sp, &key, &held, releaseHeld) == YK_OK);
        }
        HOST_REQUIRE(yk_space_destroy(sp) == YK_OK);
        HOST_EXPECT(held.calls == 1, label + " (cleanup ran once)");
        HOST_EXPECT(held.rootRemove == YK_OK && held.valueRootDestroy == YK_OK && held.handleRelease == YK_OK, label);
    }
}

} // namespace

int runSpaceAccessTests() {
    int before = hosttest::failures();
    runForeignObjectOwnership();
    runPinnedNativeHandle();
    runGateBeforeArguments();
    runSdkPropagatesFailures();
    runCleanupReentry();
    runDestroyTimeRelease();
    int n = hosttest::failures() - before;
    std::cerr << "[host] S05 gate/SDK failures: " << n << "\n";
    return n;
}
