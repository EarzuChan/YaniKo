#include "host_support.hpp"
#include "host_groups.h"

#include "dev_test_hooks.hpp"
#include "yaniko/dev.h"

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <vector>

/* S08：开发服务以开始执行替换为提交点（D4）；替换执行期间到达的保存不丢失，无需再次保存 */

namespace {

struct DevSync {
    std::mutex m;
    std::condition_variable cv;
    std::vector<std::pair<uint64_t, bool>> publishes;
    uint32_t compiles = 0;

    static void onBeforeCompile(void* user, uint64_t) {
        auto* p = static_cast<DevSync*>(user);
        std::lock_guard<std::mutex> lk(p->m);
        ++p->compiles;
        p->cv.notify_all();
    }
    static void onAfterPublish(void* user, uint64_t seq, bool published) {
        auto* p = static_cast<DevSync*>(user);
        std::lock_guard<std::mutex> lk(p->m);
        p->publishes.emplace_back(seq, published);
        p->cv.notify_all();
    }
    /* 等待某个不小于 minSeq 的请求完成发布（published 为真） */
    bool waitPublished(uint64_t minSeq) {
        std::unique_lock<std::mutex> lk(m);
        return cv.wait_for(lk, std::chrono::seconds(60), [&] {
            for (const auto& [seq, pub] : publishes) {
                if (seq >= minSeq && pub) {
                    return true;
                }
            }
            return false;
        });
    }
    /* 等待某个不小于 minSeq 的请求完成，无论是否发布候选 */
    bool waitCompleted(uint64_t minSeq) {
        std::unique_lock<std::mutex> lk(m);
        return cv.wait_for(lk, std::chrono::seconds(60), [&] {
            for (const auto& [seq, pub] : publishes) {
                if (seq >= minSeq) {
                    return true;
                }
            }
            return false;
        });
    }
    uint32_t compileCount() {
        std::lock_guard<std::mutex> lk(m);
        return compiles;
    }
};

const std::string kPrefix = "@Native(\"host_dv.barrier\")\ninternal fun barrier(): Int\n";

struct Overlap {
    YkSpace* space = nullptr;
    YkDevSession* dev = nullptr;
    DevSync sync;
    std::vector<std::string> savesDuringInit;
    uint32_t compilesBeforeCommit = 0;
    bool publishedDuringInit = false;
    bool saveIsNoop = false;
};

Overlap* g_overlap = nullptr;

void setSources(YkDevSession* dev, const std::string& src) {
    YkSourceFile f{"host_dv.yk", src.data(), src.size()};
    HOST_REQUIRE(yk_dev_set_module_sources(dev, "host_dv", &f, 1) == YK_OK);
}

/* 在候选初始化（提交点之后）中由宿主保存后续版本，并等到其候选已按旧活跃代数编译发布 */
void nativeBarrier(YkSpace*, void*, void* ret) {
    Overlap* o = g_overlap;
    for (const auto& src : o->savesDuringInit) {
        setSources(o->dev, src);
    }
    if (!o->savesDuringInit.empty()) {
        uint64_t lastSeq = 2u + static_cast<uint64_t>(o->savesDuringInit.size()) - 1u;
        o->publishedDuringInit = o->saveIsNoop ? o->sync.waitCompleted(lastSeq) : o->sync.waitPublished(lastSeq);
        // 此时 B 还在初始化。等 poll 返回后再取基数，后台可能已经开始按新代数重判
        o->compilesBeforeCommit = o->sync.compileCount();
    }
    o->savesDuringInit.clear();
    int32_t v = 0;
    std::memcpy(ret, &v, sizeof(v));
}

void openSession(Overlap& o) {
    o.space = hosttest::newVmSpace();
    const YkHostFuncSig sig{0u, 0u, nullptr, "Int"};
    HOST_REQUIRE(yk_space_bind_native(o.space, "host_dv.barrier", nativeBarrier, &sig) == YK_OK);
    o.dev = yk_dev_session_create(o.space, nullptr);
    HOST_REQUIRE(o.dev != nullptr);
    yk::dev::DevTestHooks hooks;
    hooks.user = &o.sync;
    hooks.beforeCompile = &DevSync::onBeforeCompile;
    hooks.afterPublish = &DevSync::onAfterPublish;
    yk::dev::setDevTestHooks(o.dev, &hooks);
    std::string src = kPrefix + "public fun read(): Int = 1\n";
    YkSourceFile f{"host_dv.yk", src.data(), src.size()};
    YkDevModuleSpec spec{};
    spec.module_name = "host_dv";
    spec.memory_files = &f;
    spec.memory_file_count = 1;
    HOST_REQUIRE(yk_dev_add_bytecode_module(o.dev, &spec) == YK_OK);
    HOST_REQUIRE(yk_dev_load_modules(o.dev) == YK_OK);
}

void closeSession(Overlap& o) {
    yk_dev_session_destroy(o.dev);
    HOST_REQUIRE(yk_space_destroy(o.space) == YK_OK);
    g_overlap = nullptr;
}

// D4：B 已开始执行替换，期间保存的 C 依据旧活跃代数编译；B 提交后自动按新代数重判并应用 C（热更新 B 下保留已有 val added）
void runSaveDuringCommit() {
    std::string label = "S08 save during commit";
    Overlap o;
    g_overlap = &o;
    openSession(o);
    o.savesDuringInit = {kPrefix + "public fun read(): Int = 3\ninternal val added = barrier()\n"};
    setSources(o.dev, kPrefix + "public fun read(): Int = 2\ninternal val added = barrier()\n");
    YkDevStatus st = yk_dev_wait_and_poll(o.dev, 60000, nullptr);
    HOST_EXPECT(st == YK_DEV_STATUS_APPLIED && hosttest::callInt(o.space, "host_dv", "read") == 2, label + " B applied");
    HOST_EXPECT(o.publishedDuringInit, label + " C compiled and published while B was being applied");
    st = yk_dev_wait_and_poll(o.dev, 60000, nullptr);
    HOST_EXPECT(st == YK_DEV_STATUS_APPLIED, label + " C applied without another save");
    HOST_EXPECT(hosttest::callInt(o.space, "host_dv", "read") == 3 && yk_dev_generation(o.dev) == 3u, label + " C is active at generation 3");
    HOST_EXPECT(o.sync.compileCount() > o.compilesBeforeCommit, label + " stale C re-judged against the committed version");
    HOST_EXPECT(yk_dev_poll(o.dev, nullptr) == YK_DEV_STATUS_IDLE, label + " nothing left to apply");
    closeSession(o);
}

// D4：期间连续保存 C、D 时合并为最新的 D，C 不单独生效
void runMultipleSavesDuringCommit() {
    std::string label = "S08 merged saves";
    Overlap o;
    g_overlap = &o;
    openSession(o);
    o.savesDuringInit = {kPrefix + "public fun read(): Int = 3\ninternal val added = barrier()\n", kPrefix + "public fun read(): Int = 4\ninternal val added = barrier()\n"};
    setSources(o.dev, kPrefix + "public fun read(): Int = 2\ninternal val added = barrier()\n");
    YkDevStatus st = yk_dev_wait_and_poll(o.dev, 60000, nullptr);
    HOST_EXPECT(st == YK_DEV_STATUS_APPLIED && hosttest::callInt(o.space, "host_dv", "read") == 2, label + " B applied");
    st = yk_dev_wait_and_poll(o.dev, 60000, nullptr);
    HOST_EXPECT(st == YK_DEV_STATUS_APPLIED && hosttest::callInt(o.space, "host_dv", "read") == 4 && yk_dev_generation(o.dev) == 3u, label + " latest save D applied once");
    HOST_EXPECT(yk_dev_poll(o.dev, nullptr) == YK_DEV_STATUS_IDLE, label + " intermediate save not applied afterwards");
    closeSession(o);
}

// D4：已开始的 B 回滚时活跃代数不变，期间编译的 C 仍然有效并直接应用
void runSaveDuringRolledBackCommit() {
    std::string label = "S08 save during rollback";
    Overlap o;
    g_overlap = &o;
    openSession(o);
    o.savesDuringInit = {kPrefix + "public fun read(): Int = 3\n"};
    setSources(o.dev, kPrefix + "public fun read(): Int = 2\ninternal val added = barrier()\ninternal val bad: Int = panic(\"rollback\")\n");
    YkDevStatus st = yk_dev_wait_and_poll(o.dev, 60000, nullptr);
    HOST_EXPECT(st == YK_DEV_STATUS_RUNTIME_ERROR && hosttest::callInt(o.space, "host_dv", "read") == 1 && yk_dev_generation(o.dev) == 1u, label + " B rolled back");
    st = yk_dev_wait_and_poll(o.dev, 60000, nullptr);
    HOST_EXPECT(st == YK_DEV_STATUS_APPLIED && hosttest::callInt(o.space, "host_dv", "read") == 3 && yk_dev_generation(o.dev) == 2u, label + " C applied on top of the unchanged version");
    closeSession(o);
}

// D4 + 热更新 B：B 执行期间把源码改回 A（缺少新增 val added），此时与活跃版本相同判为无变化；B 提交后按新版本重判，因删除 added 报告 RESTART_REQUIRED 而不停在静默失配
void runRevertDuringCommit() {
    std::string label = "S08 revert during commit";
    Overlap o;
    g_overlap = &o;
    openSession(o);
    o.saveIsNoop = true;
    o.savesDuringInit = {kPrefix + "public fun read(): Int = 1\n"};
    setSources(o.dev, kPrefix + "public fun read(): Int = 2\ninternal val added = barrier()\n");
    YkDevStatus st = yk_dev_wait_and_poll(o.dev, 60000, nullptr);
    HOST_EXPECT(st == YK_DEV_STATUS_APPLIED && hosttest::callInt(o.space, "host_dv", "read") == 2, label + " B applied");
    HOST_EXPECT(o.publishedDuringInit, label + " reverted save completed without a candidate while B was being applied");
    st = yk_dev_wait_and_poll(o.dev, 60000, nullptr);
    HOST_EXPECT(st == YK_DEV_STATUS_RESTART_REQUIRED && hosttest::callInt(o.space, "host_dv", "read") == 2 && yk_dev_generation(o.dev) == 2u, label + " reverted deletion rejected against committed B");
    HOST_EXPECT(o.sync.compileCount() > o.compilesBeforeCommit, label + " reverted no-op save re-judged after B committed");
    HOST_EXPECT(yk_dev_poll(o.dev, nullptr) == YK_DEV_STATUS_IDLE, label + " nothing left to apply");
    closeSession(o);
}

} // namespace

int runDevSavesTests() {
    int before = hosttest::failures();
    runSaveDuringCommit();
    runMultipleSavesDuringCommit();
    runSaveDuringRolledBackCommit();
    runRevertDuringCommit();
    int n = hosttest::failures() - before;
    std::cerr << "[host] S08 dev failures: " << n << "\n";
    return n;
}
