#pragma once

#include "coro/scheduler.h"
#include "fixture_modules.hpp"
#include "test_framework.hpp"
#include "yaniko/runtime.h"

#include <functional>
#include <initializer_list>
#include <map>
#include <string>
#include <vector>

namespace yk::test {

enum class Engine {
    Vm,
    Aot
};

// 各模块的执行模式；组合决定调用链中 VM 与 AOT 帧的穿插方式
struct Layout {
    const char* name;
    Engine std;
    Engine prims;
    Engine relay;
    Engine flow;
};

inline constexpr Layout kLayouts[] = {
    {"vm", Engine::Vm, Engine::Vm, Engine::Vm, Engine::Vm},
    {"aot", Engine::Aot, Engine::Aot, Engine::Aot, Engine::Aot},
    {"vm-aot-vm", Engine::Aot, Engine::Aot, Engine::Aot, Engine::Vm},
    {"aot-vm-aot", Engine::Vm, Engine::Vm, Engine::Vm, Engine::Aot},
};

inline constexpr Layout kVmLayout = kLayouts[0];
inline constexpr Layout kAotLayout = kLayouts[1];

// 一个真实空间：加载真实字节码或静态链接的 AOT 模块，并绑定协程原语
class ScriptHost {
public:
    explicit ScriptHost(const Layout& layout, const YkWakeSink* sink = nullptr);
    ~ScriptHost();
    ScriptHost(const ScriptHost&) = delete;
    ScriptHost& operator=(const ScriptHost&) = delete;

    YkSpace* space() const {
        return m_space;
    }
    YkScheduler* scheduler() const {
        return m_sched;
    }
    std::vector<std::string>& log() {
        return m_log;
    }
    std::string takeLog();

    void load(const std::string& name, Engine engine);
    void loadBytecode(const std::vector<uint8_t>& bytes);

    // 调用返回协程入口闭包的导出函数；闭包在返回后未被任何根引用，须立即交给协程或显式根
    template <typename Args> YkClosure* makeEntry(const char* module, const char* func, std::initializer_list<const char*> params, Args args) {
        YkClosure* closure = nullptr;
        callExport(module, func, params, &args, "Fn()->Unit", &closure);
        return closure;
    }
    YkClosure* makeEntry(const char* module, const char* func) {
        YkClosure* closure = nullptr;
        callExport(module, func, {}, nullptr, "Fn()->Unit", &closure);
        return closure;
    }
    void callExport(const char* module, const char* func, std::initializer_list<const char*> params, void* args, const char* ret, void* out);

    YkTask* spawn(YkClosure* closure, size_t stackBytes = 0u);
    // 反复驱动直到没有任务可恢复，返回总恢复次数
    uint32_t runReady();

    int addToken(YkCompletion* completion);
    // 关闭调度器并销毁空间，返回销毁状态；之后只能访问日志与计数
    YkStatus shutdown();

    // 由 coro.resource 创建的句柄在回收时计数
    static int liveResources();

    // 供测试在脚本调用 coro.call_through_host 时插入宿主侧行为
    std::function<void()> hostHook;

private:
    void bindNatives();
    static ScriptHost& of(YkSpace* space);

    friend struct NativeBindings;

    YkSpace* m_space = nullptr;
    YkScheduler* m_sched = nullptr;
    std::vector<std::string> m_log;
    std::map<int, YkCompletion*> m_tokens;
    int m_nextToken = 1;
};

const std::vector<uint8_t>& fixtureBytecode(const std::string& name);
std::string fixtureSource(const std::string& name);
FixtureModule fixtureModule(const std::string& name);

} // namespace yk::test
