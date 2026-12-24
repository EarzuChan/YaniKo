#include "script_host.hpp"

#include "core/space_internal.h"
#include "linked_images.h"

#include <atomic>
#include <cstring>

namespace yk::test {

namespace {

const char g_hostContextKey = 0;
std::atomic<int> g_liveResources{0};

void releaseResource(void* ptr) {
    delete static_cast<int*>(ptr);
    g_liveResources.fetch_sub(1);
}

// 挂起原语在正式库中将登记为标准库叶子原生函数，不计入宿主边界；测试绑定在此扣除自己这一层以得到相同语义
class LeafNative {
public:
    explicit LeafNative(YkSpace* space) : m_space(space) {
        --m_space->exec.native_depth;
    }
    ~LeafNative() {
        ++m_space->exec.native_depth;
    }
    LeafNative(const LeafNative&) = delete;
    LeafNative& operator=(const LeafNative&) = delete;

private:
    YkSpace* m_space;
};

void invokeCleanupClosure(YkSpace* space, void*, void* ref) {
    yk_closure_invoke(space, static_cast<YkClosure*>(ref), nullptr, nullptr);
}

void runEntryClosure(YkSpace* space, void*, void* ref) {
    yk_closure_invoke(space, static_cast<YkClosure*>(ref), nullptr, nullptr);
}

template <typename T> T readArg(const void* args, size_t offset = 0u) {
    T value{};
    std::memcpy(&value, static_cast<const uint8_t*>(args) + offset, sizeof(T));
    return value;
}

} // namespace

struct NativeBindings {
    static void yieldNow(YkSpace* space, void*, void*) {
        LeafNative leaf(space);
        ykrt_task_yield(space);
    }
    static void canSuspend(YkSpace* space, void*, void* ret) {
        LeafNative leaf(space);
        *static_cast<uint8_t*>(ret) = ykrt_coro_can_suspend(space) ? 1u : 0u;
    }
    static void await(YkSpace* space, void* args, void* ret) {
        ScriptHost& host = ScriptHost::of(space);
        const auto it = host.m_tokens.find(readArg<int32_t>(args));
        if (it == host.m_tokens.end()) {
            yk_panic(space, "unknown completion token");
        }
        YkCompletion* completion = it->second;
        host.m_tokens.erase(it);
        YkPayloadReleaseFn release = nullptr;
        void* data = nullptr;
        {
            LeafNative leaf(space);
            data = ykrt_task_await(space, completion, &release);
        }
        *static_cast<int32_t*>(ret) = (data != nullptr) ? *static_cast<int32_t*>(data) : 0;
        if (release != nullptr) {
            release(data);
        }
    }
    static void cleanupPush(YkSpace* space, void* args, void*) {
        ykrt_cleanup_push(space, invokeCleanupClosure, nullptr, readArg<void*>(args));
    }
    static void cleanupPop(YkSpace* space, void*, void*) {
        LeafNative leaf(space);
        ykrt_cleanup_run_to(space, space->exec.cleanup_len - 1u);
    }
    static void trace(YkSpace* space, void* args, void*) {
        const YkString* text = readArg<const YkString*>(args);
        ScriptHost::of(space).m_log.emplace_back(yk_string_data(text), yk_string_len(text));
    }
    static void resource(YkSpace* space, void* args, void* ret) {
        g_liveResources.fetch_add(1);
        YkNativeHandle* handle = yk_native_handle_new(space, 0x52u, new int(readArg<int32_t>(args)), releaseResource);
        std::memcpy(ret, &handle, sizeof(handle));
    }
    static void callThroughHost(YkSpace* space, void* args, void*) {
        ScriptHost& host = ScriptHost::of(space);
        if (host.hostHook) {
            host.hostHook();
        }
        YkClosure* action = readArg<YkClosure*>(args);
        const YkHostFuncSig sig{0u, 0u, nullptr, "Unit"};
        yk_closure_call(space, action, &sig, nullptr, nullptr);
    }
};

ScriptHost& ScriptHost::of(YkSpace* space) {
    return *static_cast<ScriptHost*>(yk_space_get_host_context(space, &g_hostContextKey));
}

void ScriptHost::bindNatives() {
    static const char* const kInt[] = {"Int"};
    static const char* const kString[] = {"String"};
    static const char* const kAction[] = {"Fn()->Unit"};
    struct Binding {
        const char* name;
        YkNativeFn fn;
        YkHostFuncSig sig;
    };
    const Binding bindings[] = {
        {"coro.yield", NativeBindings::yieldNow, {0u, 0u, nullptr, "Unit"}},
        {"coro.can_suspend", NativeBindings::canSuspend, {0u, 0u, nullptr, "Boolean"}},
        {"coro.await", NativeBindings::await, {0u, 1u, kInt, "Int"}},
        {"coro.cleanup_push", NativeBindings::cleanupPush, {0u, 1u, kAction, "Unit"}},
        {"coro.cleanup_pop", NativeBindings::cleanupPop, {0u, 0u, nullptr, "Unit"}},
        {"coro.trace", NativeBindings::trace, {0u, 1u, kString, "Unit"}},
        {"coro.resource", NativeBindings::resource, {0u, 1u, kInt, "NativeHandle"}},
        {"coro.call_through_host", NativeBindings::callThroughHost, {0u, 1u, kAction, "Unit"}},
    };
    for (const Binding& b : bindings) {
        YK_ASSERT_EQ(yk_space_bind_native(m_space, b.name, b.fn, &b.sig), YK_OK);
    }
}

ScriptHost::ScriptHost(const Layout& layout, const YkWakeSink* sink) {
    yk_vm_install();
    m_space = yk_space_create();
    YK_ASSERT_TRUE(m_space != nullptr);
    YK_ASSERT_EQ(yk_space_register_std_natives(m_space), YK_OK);
    YK_ASSERT_EQ(yk_space_set_host_context(m_space, &g_hostContextKey, this, nullptr), YK_OK);
    bindNatives();
    load("std", layout.std);
    load("coro_prims", layout.prims);
    load("coro_relay", layout.relay);
    load("coro_flow", layout.flow);
    YK_ASSERT_EQ(ykrt_sched_create(m_space, sink, &m_sched), YK_OK);
}

YkStatus ScriptHost::shutdown() {
    if (m_space == nullptr) {
        return YK_OK;
    }
    YkStatus st = ykrt_sched_close(m_sched);
    if (st == YK_OK) {
        m_sched = nullptr;
        for (const auto& [token, completion] : m_tokens) {
            ykrt_completion_discard(completion);
        }
        m_tokens.clear();
        st = yk_space_destroy(m_space);
    }
    if (st == YK_OK) {
        m_space = nullptr;
    }
    return st;
}

ScriptHost::~ScriptHost() {
    shutdown();
}

std::string ScriptHost::takeLog() {
    std::string out;
    for (const auto& line : m_log) {
        out += (out.empty() ? "" : "|") + line;
    }
    m_log.clear();
    return out;
}

void ScriptHost::loadBytecode(const std::vector<uint8_t>& bytes) {
    if (yk_space_load_module(m_space, bytes.data(), bytes.size(), nullptr, 0u) != YK_OK) {
        throw TestFailure(std::string("failed to load bytecode: ") + yk_space_last_error(m_space));
    }
}

void ScriptHost::load(const std::string& name, Engine engine) {
    if (engine == Engine::Vm) {
        loadBytecode(fixtureBytecode(name));
        return;
    }
    uint8_t reference[256];
    const size_t size = yk_linked_module_reference(name.c_str(), reference, sizeof(reference));
    if (yk_space_load_module(m_space, reference, size, nullptr, 0u) != YK_OK) {
        throw TestFailure("failed to load AOT module '" + name + "': " + yk_space_last_error(m_space));
    }
}

void ScriptHost::callExport(const char* module, const char* func, std::initializer_list<const char*> params, void* args, const char* ret, void* out) {
    const YkHostFuncSig sig{0u, static_cast<uint32_t>(params.size()), params.size() > 0u ? params.begin() : nullptr, ret};
    if (yk_space_call(m_space, module, func, &sig, args, out) != YK_OK) {
        throw TestFailure(std::string("call to '") + func + "' failed: " + yk_space_last_error(m_space));
    }
}

YkTask* ScriptHost::spawn(YkClosure* closure, size_t stackBytes) {
    YkTask* task = nullptr;
    const YkCoroOptions options{stackBytes, closure};
    if (ykrt_sched_spawn(m_sched, runEntryClosure, nullptr, &options, &task) != YK_OK) {
        throw TestFailure(std::string("failed to start task: ") + yk_space_last_error(m_space));
    }
    return task;
}

uint32_t ScriptHost::runReady() {
    uint32_t total = 0u;
    for (;;) {
        uint32_t resumed = 0u;
        YK_ASSERT_EQ(ykrt_sched_pump(m_sched, &resumed), YK_OK);
        if (resumed == 0u) {
            return total;
        }
        total += resumed;
    }
}

int ScriptHost::addToken(YkCompletion* completion) {
    m_tokens[m_nextToken] = completion;
    return m_nextToken++;
}

int ScriptHost::liveResources() {
    return g_liveResources.load();
}

std::string fixtureSource(const std::string& name) {
    return fixtureModule(name).files.front().source;
}

FixtureModule fixtureModule(const std::string& name) {
    static const std::vector<FixtureModule> modules = loadFixtureModules(YK_COROUTINE_FIXTURE_DIR);
    for (const auto& unit : modules) {
        if (unit.name == name) {
            return unit;
        }
    }
    throw TestFailure("unknown fixture module '" + name + "'");
}

const std::vector<uint8_t>& fixtureBytecode(const std::string& name) {
    static std::map<std::string, std::vector<uint8_t>> cache;
    auto it = cache.find(name);
    if (it == cache.end()) {
        it = cache.emplace(name, compileFixture(fixtureModule(name), YK_COMPILE_BYTECODE).bytes).first;
    }
    return it->second;
}

} // namespace yk::test
