#include "host_groups.h"

#include "dev_test_hooks.hpp"
#include "yaniko/compiler.h"
#include "yaniko/dev.h"
#include "yaniko/runtime.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

#define DEV_EXPECT(cond, label)                                                                                                                                                                                                                \
    do {                                                                                                                                                                                                                                       \
        if (!(cond)) {                                                                                                                                                                                                                         \
            ++g_failures;                                                                                                                                                                                                                      \
            std::cerr << "[dev_candidates] FAIL " << (label) << " (line " << __LINE__ << "): " << #cond << "\n";                                                                                                                               \
        }                                                                                                                                                                                                                                      \
    } while (false)

#define DEV_REQUIRE(cond)                                                                                                                                                                                                                      \
    do {                                                                                                                                                                                                                                       \
        if (!(cond)) {                                                                                                                                                                                                                         \
            std::cerr << "[dev_candidates] REQUIRE FAILED at line " << __LINE__ << ": " << #cond << "\n";                                                                                                                                      \
            std::exit(1);                                                                                                                                                                                                                      \
        }                                                                                                                                                                                                                                      \
    } while (false)

/* 后台编译线程同步点：记录编译与发布事件，并可在编译前或发布前挂起工作线程，不依赖 sleep */
struct SyncProbe {
    std::mutex m;
    std::condition_variable cv;
    std::vector<uint64_t> compiled;
    std::vector<std::pair<uint64_t, bool>> publishes;
    uint32_t compileCalls = 0;
    bool holdBeforeCompile = false;
    bool holdBeforePublish = false;
    bool parkedCompile = false;
    bool parkedPublish = false;

    static void onBeforeCompile(void* user, uint64_t seq) {
        auto* p = static_cast<SyncProbe*>(user);
        std::unique_lock<std::mutex> lk(p->m);
        ++p->compileCalls;
        (void)seq;
        if (p->holdBeforeCompile) {
            p->parkedCompile = true;
            p->cv.notify_all();
            p->cv.wait(lk, [&] { return !p->holdBeforeCompile; });
            p->parkedCompile = false;
        }
    }
    static void onBeforePublish(void* user, uint64_t seq) {
        auto* p = static_cast<SyncProbe*>(user);
        std::unique_lock<std::mutex> lk(p->m);
        p->compiled.push_back(seq);
        p->cv.notify_all();
        if (p->holdBeforePublish) {
            p->parkedPublish = true;
            p->cv.notify_all();
            p->cv.wait(lk, [&] { return !p->holdBeforePublish; });
            p->parkedPublish = false;
        }
    }
    static void onAfterPublish(void* user, uint64_t seq, bool published) {
        auto* p = static_cast<SyncProbe*>(user);
        std::lock_guard<std::mutex> lk(p->m);
        p->publishes.emplace_back(seq, published);
        p->cv.notify_all();
    }
    template <typename Pred> bool waitUntil(Pred pred) {
        std::unique_lock<std::mutex> lk(m);
        return cv.wait_for(lk, std::chrono::seconds(30), pred);
    }
    size_t publishCount() {
        std::lock_guard<std::mutex> lk(m);
        return publishes.size();
    }
    void release() {
        std::lock_guard<std::mutex> lk(m);
        holdBeforeCompile = false;
        holdBeforePublish = false;
        cv.notify_all();
    }
};

std::string version(int v) {
    return "public fun read(): Int = " + std::to_string(v) + "\n";
}

struct DevFixture {
    YkSpace* space = nullptr;
    YkDevSession* dev = nullptr;
    SyncProbe probe;

    DevFixture() {
        space = yk_space_create();
        DEV_REQUIRE(yk_space_register_std_natives(space) == YK_OK);
        DEV_REQUIRE(yk_space_load_module_file(space, YK_STD_YKB_PATH, nullptr, 0u) == YK_OK);
        dev = yk_dev_session_create(space, nullptr);
        DEV_REQUIRE(dev != nullptr);
        yk::dev::DevTestHooks hooks;
        hooks.user = &probe;
        hooks.beforeCompile = &SyncProbe::onBeforeCompile;
        hooks.beforePublish = &SyncProbe::onBeforePublish;
        hooks.afterPublish = &SyncProbe::onAfterPublish;
        yk::dev::setDevTestHooks(dev, &hooks);
        std::string a = version(1);
        YkSourceFile f{"candidate.yk", a.data(), a.size()};
        YkDevModuleSpec spec{};
        spec.module_name = "b4";
        spec.memory_files = &f;
        spec.memory_file_count = 1;
        DEV_REQUIRE(yk_dev_add_bytecode_module(dev, &spec) == YK_OK);
        DEV_REQUIRE(yk_dev_load_modules(dev) == YK_OK);
    }
    ~DevFixture() {
        probe.release();
        yk_dev_session_destroy(dev);
        yk_space_destroy(space);
    }
    void set(const std::string& src) {
        YkSourceFile f{"candidate.yk", src.data(), src.size()};
        DEV_REQUIRE(yk_dev_set_module_sources(dev, "b4", &f, 1) == YK_OK);
    }
    int32_t read() {
        const YkHostFuncSig sig{0u, 0u, nullptr, "Int"};
        int32_t v = -1;
        return yk_space_call(space, "b4", "read", &sig, nullptr, &v) == YK_OK ? v : -1;
    }
    YkDevStatus waitPoll() {
        const YkDevEvent* ev = nullptr;
        return yk_dev_wait_and_poll(dev, 30000, &ev);
    }
    bool waitPublished(size_t n) {
        return probe.waitUntil([&] { return probe.publishes.size() >= n; });
    }
};

void runAbaPublished() {
    std::string label = "R06 A-B-A (B published, not polled)";
    DevFixture fx;
    fx.set(version(2));
    DEV_REQUIRE(fx.waitPublished(1u));
    fx.set(version(1));
    YkDevStatus st = fx.waitPoll();
    DEV_EXPECT(st == YK_DEV_STATUS_IDLE, label + " poll is idle");
    DEV_EXPECT(yk_dev_generation(fx.dev) == 1u, label + " generation not advanced");
    DEV_EXPECT(fx.read() == 1, label + " B never applied");
    DEV_EXPECT(yk_dev_poll(fx.dev, nullptr) == YK_DEV_STATUS_IDLE, label + " no late event");
}

void runAbaCompiling() {
    std::string label = "R06 A-B-A (B parked before publish)";
    DevFixture fx;
    {
        std::lock_guard<std::mutex> lk(fx.probe.m);
        fx.probe.holdBeforePublish = true;
    }
    fx.set(version(2));
    DEV_REQUIRE(fx.probe.waitUntil([&] { return fx.probe.parkedPublish; }));
    fx.set(version(1));
    fx.probe.release();
    DEV_REQUIRE(fx.waitPublished(1u));
    DEV_EXPECT(!fx.probe.publishes[0].second, label + " stale B dropped at publish");
    DEV_EXPECT(fx.waitPoll() == YK_DEV_STATUS_IDLE && yk_dev_generation(fx.dev) == 1u && fx.read() == 1, label + " idle, no apply");
}

void runAbc() {
    std::string label = "R06 A-B-C";
    DevFixture fx;
    fx.set(version(2));
    DEV_REQUIRE(fx.waitPublished(1u));
    fx.set(version(3));
    YkDevStatus st = fx.waitPoll();
    DEV_EXPECT(st == YK_DEV_STATUS_APPLIED, label + " applied");
    DEV_EXPECT(fx.read() == 3 && yk_dev_generation(fx.dev) == 2u, label + " only C applied once");
    DEV_EXPECT(yk_dev_poll(fx.dev, nullptr) == YK_DEV_STATUS_IDLE, label + " B not applied afterwards");
}

void runSameSaves() {
    std::string label = "R06 repeated identical saves";
    DevFixture fx;
    fx.set(version(2));
    DEV_REQUIRE(fx.waitPublished(1u));
    fx.set(version(2));
    YkDevStatus st = fx.waitPoll();
    DEV_EXPECT(st == YK_DEV_STATUS_APPLIED && fx.read() == 2 && yk_dev_generation(fx.dev) == 2u, label + " applied once");
    DEV_EXPECT(yk_dev_poll(fx.dev, nullptr) == YK_DEV_STATUS_IDLE && yk_dev_generation(fx.dev) == 2u, label + " no duplicate apply");
    std::lock_guard<std::mutex> lk(fx.probe.m);
    DEV_EXPECT(fx.probe.compileCalls == 1u, label + " identical sources not recompiled");
}

void runStaleError() {
    std::string label = "R06 A-error-A";
    DevFixture fx;
    fx.set("public fun read(): Int = \n");
    DEV_REQUIRE(fx.waitPublished(1u));
    fx.set(version(1));
    const YkDevEvent* ev = nullptr;
    YkDevStatus st = yk_dev_wait_and_poll(fx.dev, 30000, &ev);
    DEV_EXPECT(st == YK_DEV_STATUS_IDLE && ev == nullptr, label + " stale compile error not reported");
    DEV_EXPECT(yk_dev_generation(fx.dev) == 1u && fx.read() == 1, label + " active version kept");
}

void runCompileCommitInterleave() {
    std::string label = "R06 compile/commit interleave";
    DevFixture fx;
    fx.set(version(2));
    DEV_REQUIRE(fx.waitPublished(1u));
    {
        std::lock_guard<std::mutex> lk(fx.probe.m);
        fx.probe.holdBeforeCompile = true;
    }
    fx.set(version(3));
    DEV_REQUIRE(fx.probe.waitUntil([&] { return fx.probe.parkedCompile; }));
    YkDevStatus mid = yk_dev_poll(fx.dev, nullptr);
    DEV_EXPECT(mid == YK_DEV_STATUS_IDLE && yk_dev_generation(fx.dev) == 1u && fx.read() == 1, label + " stale B not committed while C compiles");
    fx.probe.release();
    YkDevStatus st = fx.waitPoll();
    DEV_EXPECT(st == YK_DEV_STATUS_APPLIED && fx.read() == 3 && yk_dev_generation(fx.dev) == 2u, label + " C committed");
}

std::vector<uint8_t> compileVm(const std::string& src) {
    YkCompileOptions opts{};
    opts.module_name = "b4";
    opts.file_path = "candidate.yk";
    opts.source_utf8 = src.data();
    opts.source_len = src.size();
    opts.mode = YK_COMPILE_BYTECODE;
    opts.arch = YK_ARCH_X64;
    YkCompileResult* res = yk_compile(&opts);
    DEV_REQUIRE(res != nullptr && yk_compile_succeeded(res));
    size_t sz = 0;
    const uint8_t* ptr = yk_compile_output_bytes(res, &sz);
    std::vector<uint8_t> out(ptr, ptr + sz);
    yk_compile_result_destroy(res);
    return out;
}

void runExternalBypass() {
    std::string label = "R06 host bypass";
    DevFixture fx;
    fx.set(version(2));
    DEV_REQUIRE(fx.waitPublished(1u));
    auto bc = compileVm(version(4));
    DEV_REQUIRE(yk_space_hot_replace_module(fx.space, bc.data(), bc.size()) == YK_OK);
    YkDevStatus st = yk_dev_poll(fx.dev, nullptr);
    DEV_EXPECT(st == YK_DEV_STATUS_RESTART_REQUIRED, label + " candidate based on old space state rejected");
    DEV_EXPECT(fx.read() == 4 && yk_dev_generation(fx.dev) == 1u, label + " candidate not applied over external replacement");
}

} // namespace

int runDevCandidatesTests() {
    g_failures = 0;
    runAbaPublished();
    runAbaCompiling();
    runAbc();
    runSameSaves();
    runStaleError();
    runCompileCommitInterleave();
    runExternalBypass();
    std::cerr << "[dev_candidates] R06 regression failures: " << g_failures << "\n";
    return g_failures;
}
