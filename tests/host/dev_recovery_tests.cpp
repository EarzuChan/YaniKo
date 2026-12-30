#include "host_support.hpp"
#include "host_groups.h"

#include "dev_test_hooks.hpp"
#include "yaniko/dev.h"

#include <mutex>
#include <random>

/*
 * D4：保存、编译完成、候选发布、提交、回滚与宿主绕开会话的替换都经同一套状态推进。不变式：开发服务没有正在执行的工作时，
 * 最新保存要么已经生效，要么存在对应的候选或已交付的错误，不需要再次保存。交错由测试钩子与候选初始化中的宿主回调确定，不靠 sleep
 */

namespace {

enum class SaveKind {
    Valid,
    CompileError,
    RuntimeError,
    RestartRequired
};

struct Version {
    SaveKind kind = SaveKind::Valid;
    int32_t value = 0;
    std::string src;
};

const std::string kDevPrefix = "@Native(\"host_rd.barrier\")\ninternal fun barrier(): Int\n";

Version makeVersion(SaveKind kind, int32_t value, bool barrierHook, const std::vector<int32_t>& keepHooks = {}) {
    Version v;
    v.kind = kind;
    v.value = value;
    if (kind == SaveKind::CompileError) {
        v.src = kDevPrefix + "public fun read(): Int = \"not an int " + std::to_string(value) + "\"\n";
        return v;
    }
    v.src = kDevPrefix + "public fun read(): Int = " + std::to_string(value) + "\n";
    for (int32_t h : keepHooks) {
        if (!barrierHook || h != value) {
            v.src += "val hook" + std::to_string(h) + " = barrier()\n";
        }
    }
    if (barrierHook) {
        v.src += "val hook" + std::to_string(value) + " = barrier()\n";
    }
    if (kind == SaveKind::RuntimeError) {
        v.src += "val boom" + std::to_string(value) + ": Int = panic(\"boom " + std::to_string(value) + "\")\n";
    }
    return v;
}

struct DevRig {
    YkSpace* space = nullptr;
    YkDevSession* dev = nullptr;
    std::mutex m;
    uint32_t compiles = 0;
    Version latest;
    std::vector<Version> savesInInit;
    YkDevStatus lastStatusSinceSave = YK_DEV_STATUS_IDLE;
};

DevRig* g_rig = nullptr;

void onBeforeCompile(void* user, uint64_t) {
    auto* r = static_cast<DevRig*>(user);
    std::lock_guard<std::mutex> lk(r->m);
    ++r->compiles;
}

uint32_t compileCount(DevRig& r) {
    std::lock_guard<std::mutex> lk(r.m);
    return r.compiles;
}

void saveVersion(DevRig& r, const Version& v) {
    YkSourceFile f{"host_rd.yk", v.src.data(), v.src.size()};
    HOST_REQUIRE(yk_dev_set_module_sources(r.dev, "host_rd", &f, 1) == YK_OK);
    r.latest = v;
    r.lastStatusSinceSave = YK_DEV_STATUS_IDLE;
}

/* 候选初始化（提交点之后）中按计划保存后续版本，并等后台按旧活跃代数处理完毕 */
void nativeBarrier(YkSpace*, void*, void* ret) {
    DevRig* r = g_rig;
    std::vector<Version> todo;
    todo.swap(r->savesInInit);
    for (const auto& v : todo) {
        saveVersion(*r, v);
    }
    if (!todo.empty()) {
        bool conv = false;
        HOST_EXPECT(yk::dev::waitDevSessionQuiescent(r->dev, 60000u, &conv) && conv, "D4 converged while a replacement is executing");
    }
    int32_t zero = 0;
    std::memcpy(ret, &zero, sizeof(zero));
}

void openRig(DevRig& r) {
    r.space = hosttest::newVmSpace();
    const YkHostFuncSig sig{0u, 0u, nullptr, "Int"};
    HOST_REQUIRE(yk_space_bind_native(r.space, "host_rd.barrier", nativeBarrier, &sig) == YK_OK);
    r.dev = yk_dev_session_create(r.space, nullptr);
    HOST_REQUIRE(r.dev != nullptr);
    yk::dev::DevTestHooks hooks;
    hooks.user = &r;
    hooks.beforeCompile = &onBeforeCompile;
    yk::dev::setDevTestHooks(r.dev, &hooks);
    r.latest = makeVersion(SaveKind::Valid, 1, false);
    YkSourceFile f{"host_rd.yk", r.latest.src.data(), r.latest.src.size()};
    YkDevModuleSpec spec{};
    spec.module_name = "host_rd";
    spec.memory_files = &f;
    spec.memory_file_count = 1;
    HOST_REQUIRE(yk_dev_add_bytecode_module(r.dev, &spec) == YK_OK);
    HOST_REQUIRE(yk_dev_load_modules(r.dev) == YK_OK);
    g_rig = &r;
}

void closeRig(DevRig& r) {
    yk_dev_session_destroy(r.dev);
    HOST_REQUIRE(yk_space_destroy(r.space) == YK_OK);
    g_rig = nullptr;
}

int32_t activeValue(DevRig& r) {
    return hosttest::callInt(r.space, "host_rd", "read");
}

/* 每个静止点都核对不变式；poll 交付的结果记入最新保存之后的状态 */
YkDevStatus pollOnce(DevRig& r, const std::string& label) {
    bool conv = false;
    HOST_EXPECT(yk::dev::waitDevSessionQuiescent(r.dev, 60000u, &conv), label + " background became quiescent");
    HOST_EXPECT(conv, label + " D4 invariant holds at a quiescent point");
    YkDevStatus st = yk_dev_poll(r.dev, nullptr);
    if (st != YK_DEV_STATUS_IDLE) {
        r.lastStatusSinceSave = st;
    }
    return st;
}

void drain(DevRig& r, const std::string& label) {
    for (int i = 0; i < 32; ++i) {
        if (pollOnce(r, label) == YK_DEV_STATUS_IDLE) {
            bool conv = false;
            HOST_REQUIRE(yk::dev::waitDevSessionQuiescent(r.dev, 60000u, &conv));
            if (yk_dev_poll(r.dev, nullptr) == YK_DEV_STATUS_IDLE) {
                HOST_EXPECT(conv, label + " converged after draining");
                return;
            }
        }
    }
    HOST_EXPECT(false, label + " drain did not settle");
}

void expectLatestOutcome(DevRig& r, const std::string& label) {
    switch (r.latest.kind) {
    case SaveKind::Valid:
        HOST_EXPECT(activeValue(r) == r.latest.value, label + " latest valid save is active without another save (expected " + std::to_string(r.latest.value) + ", got " + std::to_string(activeValue(r)) + ")");
        break;
    case SaveKind::CompileError:
        HOST_EXPECT(r.lastStatusSinceSave == YK_DEV_STATUS_COMPILE_ERROR, label + " compile error of the latest save delivered");
        break;
    case SaveKind::RuntimeError:
        HOST_EXPECT(r.lastStatusSinceSave == YK_DEV_STATUS_RUNTIME_ERROR, label + " runtime error of the latest save delivered");
        break;
    case SaveKind::RestartRequired:
        HOST_EXPECT(r.lastStatusSinceSave == YK_DEV_STATUS_RESTART_REQUIRED, label + " restart required of the latest incompatible save delivered");
        break;
    }
}

/* 确定性：显式重复保存同一错误内容会重新得到结果；已交付的错误不会在空闲轮询中被反复编译 */
void runDeliveredErrors() {
    std::string label = "D4 delivered errors";
    DevRig r;
    openRig(r);
    saveVersion(r, makeVersion(SaveKind::CompileError, 2, false));
    drain(r, label);
    expectLatestOutcome(r, label + " first");
    uint32_t compiles = compileCount(r);
    for (int i = 0; i < 3; ++i) {
        HOST_EXPECT(pollOnce(r, label) == YK_DEV_STATUS_IDLE, label + " idle polls stay idle");
    }
    HOST_EXPECT(compileCount(r) == compiles, label + " delivered error is not recompiled while idle");
    saveVersion(r, makeVersion(SaveKind::CompileError, 2, false));
    drain(r, label);
    expectLatestOutcome(r, label + " resave");
    HOST_EXPECT(compileCount(r) == compiles + 1u, label + " explicit resave is judged again");
    saveVersion(r, makeVersion(SaveKind::Valid, 3, false));
    drain(r, label);
    expectLatestOutcome(r, label + " recovery");
    closeRig(r);
}

/* 独占打开模拟编辑器保存期间的读失败：没有新源码摘要也必须交付错误，后续保存可正常恢复 */
void runDiskReadFailure() {
    auto* space = hosttest::newVmSpace();
    auto* dev = yk_dev_session_create(space, nullptr);
    HOST_REQUIRE(dev != nullptr);
    auto path = std::filesystem::path(YK_STD_YKB_PATH).parent_path() / "host__runs" / ("disk_" + std::to_string(GetCurrentProcessId())) / "disk.yk";
    hosttest::writeLf(path, "namespace disk\npublic fun read(): Int = 1\n");
    std::string file = path.string();
    const char* name = file.c_str();
    YkDevModuleSpec spec{};
    spec.module_name = "disk";
    spec.disk_files = &name;
    spec.disk_file_count = 1;
    HOST_REQUIRE(yk_dev_add_bytecode_module(dev, &spec) == YK_OK);
    HOST_REQUIRE(yk_dev_load_modules(dev) == YK_OK);
    HANDLE held = CreateFileA(name, GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    HOST_REQUIRE(held != INVALID_HANDLE_VALUE);
    HOST_REQUIRE(yk_dev_notify_file_changed(dev, name) == YK_OK);
    const YkDevEvent* event = nullptr;
    HOST_EXPECT(yk_dev_wait_and_poll(dev, 60000u, &event) == YK_DEV_STATUS_COMPILE_ERROR, "D4 disk read failure is delivered");
    HOST_EXPECT(event != nullptr && event->failed_module != nullptr && std::string(event->failed_module) == "disk", "D4 disk error names the module");
    CloseHandle(held);
    HOST_EXPECT(yk_dev_poll(dev, nullptr) == YK_DEV_STATUS_IDLE && hosttest::callInt(space, "disk", "read") == 1, "D4 disk error delivered once without applying anything");
    hosttest::writeLf(path, "namespace disk\npublic fun read(): Int = 2\n");
    HOST_REQUIRE(yk_dev_notify_file_changed(dev, name) == YK_OK);
    HOST_EXPECT(yk_dev_wait_and_poll(dev, 60000u, nullptr) == YK_DEV_STATUS_APPLIED && hosttest::callInt(space, "disk", "read") == 2, "D4 disk recovery");
    yk_dev_session_destroy(dev);
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
}

/* 确定性：宿主绕开会话替换后，会话交付需要重启的结果并收敛，不进入反复编译 */
void runHostBypass() {
    std::string label = "D4 host bypass";
    DevRig r;
    openRig(r);
    Version bypass = makeVersion(SaveKind::Valid, 50, false);
    HOST_REQUIRE(hosttest::hotReplace(r.space, "host_rd", bypass.src) == YK_OK);
    saveVersion(r, makeVersion(SaveKind::Valid, 4, false));
    drain(r, label);
    HOST_EXPECT(r.lastStatusSinceSave == YK_DEV_STATUS_RESTART_REQUIRED, label + " restart required delivered");
    HOST_EXPECT(activeValue(r) == 50, label + " session did not overwrite the host's replacement");
    uint32_t compiles = compileCount(r);
    HOST_EXPECT(pollOnce(r, label) == YK_DEV_STATUS_IDLE && compileCount(r) == compiles, label + " no repeated work after delivery");
    closeRig(r);
}

/* 确定性：提交与回滚期间的保存与回退（热更新 B 下保留已提交 hook，缺失已提交 hook 的回退报 RESTART_REQUIRED） */
void runCommitInterleavings() {
    struct Case {
        const char* name;
        SaveKind outer;
        std::vector<Version> inInit;
        int32_t expectedActiveAfterRestart = 0;
    };
    const Case cases[] = {
        {"valid save during commit", SaveKind::Valid, {makeVersion(SaveKind::Valid, 30, false, {20})}, 0},     {"error save during commit", SaveKind::Valid, {makeVersion(SaveKind::CompileError, 31, false)}, 0},
        {"revert during commit", SaveKind::Valid, {makeVersion(SaveKind::RestartRequired, 1, false, {})}, 20}, {"valid save during rollback", SaveKind::RuntimeError, {makeVersion(SaveKind::Valid, 32, false)}, 0},
        {"revert during rollback", SaveKind::RuntimeError, {makeVersion(SaveKind::Valid, 1, false)}, 0},       {"runtime error save during commit", SaveKind::Valid, {makeVersion(SaveKind::RuntimeError, 33, false, {20})}, 0},
    };
    for (const Case& c : cases) {
        std::string label = std::string("D4 ") + c.name;
        DevRig r;
        openRig(r);
        r.savesInInit = c.inInit;
        saveVersion(r, makeVersion(c.outer, 20, true));
        Version expectedLatest = c.inInit.back();
        drain(r, label);
        HOST_EXPECT(r.latest.src == expectedLatest.src, label + " latest save recorded");
        expectLatestOutcome(r, label);
        if (expectedLatest.kind == SaveKind::RestartRequired) {
            HOST_EXPECT(activeValue(r) == c.expectedActiveAfterRestart, label + " incompatible revert preserves committed version");
        }
        closeRig(r);
    }
}

/* 固定种子的随机交错：保存、错误保存、回退、轮询与候选初始化中的保存任意组合，每个静止点都满足不变式 */
void runSeededInterleavings(uint32_t seed) {
    std::string label = "D4 seed " + std::to_string(seed);
    DevRig r;
    openRig(r);
    std::mt19937 rng(seed);
    int32_t nextValue = 100;
    std::vector<int32_t> hooks;
    auto randomVersion = [&](bool allowBarrier) {
        uint32_t k = rng() % 10u;
        if (k == 0u) {
            return makeVersion(SaveKind::CompileError, nextValue++, false);
        }
        if (k == 1u) {
            return makeVersion(SaveKind::RuntimeError, nextValue++, allowBarrier && (rng() % 2u) == 0u, hooks);
        }
        if (k == 2u) {
            return makeVersion(SaveKind::Valid, activeValue(r), false, hooks);
        }
        bool useBarrier = allowBarrier && (rng() % 3u) == 0u;
        int32_t val = nextValue++;
        Version v = makeVersion(SaveKind::Valid, val, useBarrier, hooks);
        if (useBarrier) {
            hooks.push_back(val);
        }
        return v;
    };
    for (int step = 0; step < 24; ++step) {
        uint32_t op = rng() % 5u;
        if (op <= 2u) {
            Version v = randomVersion(true);
            if (v.src.find("barrier()") != std::string::npos && v.src.find("val hook") != std::string::npos) {
                uint32_t n = 1u + rng() % 2u;
                for (uint32_t i = 0; i < n; ++i) {
                    r.savesInInit.push_back(randomVersion(false));
                }
            }
            saveVersion(r, v);
        } else if (op == 3u) {
            pollOnce(r, label + " step " + std::to_string(step));
        } else {
            drain(r, label + " step " + std::to_string(step));
            expectLatestOutcome(r, label + " step " + std::to_string(step));
        }
    }
    r.savesInInit.clear();
    saveVersion(r, makeVersion(SaveKind::Valid, nextValue++, false, hooks));
    drain(r, label + " final");
    expectLatestOutcome(r, label + " final");
    closeRig(r);
}

} // namespace

int runDevRecoveryTests() {
    int before = hosttest::failures();
    runDeliveredErrors();
    runDiskReadFailure();
    runHostBypass();
    runCommitInterleavings();
    for (uint32_t seed : {11u, 29u, 47u, 83u}) {
        runSeededInterleavings(seed);
    }
    int n = hosttest::failures() - before;
    std::cerr << "[host] dev failures: " << n << "\n";
    return n;
}
