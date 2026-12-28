#include "host_groups.h"
#include "coroutine_support.hpp"

namespace {

using namespace hosttest;
using namespace hosttest::coroutine;

struct alignas(64) Parcel {
    YkString* text;
    int32_t n;
};

// 每个值只通过下一层结构间接持有动态字符串。叶子到最外层超过旧递归探测的 64 层
void checkDeepValue() {
    auto* space = newVmSpace();
    std::string source = "struct Nest0(val value: String)\n";
    std::string body = "    val v0 = Nest0(\"value-\" + n)\n";
    std::string path = ".value";
    for (int i = 1; i <= 70; ++i) {
        auto now = std::to_string(i);
        auto prev = std::to_string(i - 1);
        source += "struct Nest" + now + "(val value: Nest" + prev + ")\n";
        body += "    val v" + now + " = Nest" + now + "(v" + prev + ")\n";
        path += ".value";
    }
    source += "suspend fun nested(n: Int): Nest70 {\n" + body + "    __yk_proto_yield()\n    return v70\n}\n";
    source += "public suspend fun entry(n: Int): Int {\n    val value = nested(n)\n    __yk_proto_yield()\n    return value" + path + ".length\n}\n";
    HOST_REQUIRE(loadVm(space, "deepvalue", source) == YK_OK);
    int32_t n = 27;
    auto* task = start(space, "entry", &n, sizeof(n), "deepvalue");
    HOST_REQUIRE(state(space, task) == YK_TASK_READY);
    finish(space, task);
    HOST_REQUIRE(intResult(space, task) == 8);
    HOST_REQUIRE(ykrt_coro_release(space, task) == YK_OK);
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
}

// context 插件在逻辑 HIR 层织入提供者、入口与退出调用。函数引用捕获隐藏实参且只求值一次
void checkPlugin(bool vm) {
    auto* space = vm ? newVmSpace() : newAotSpace();
    loadImage(space, vm ? YK_CORO_DIR "/coro_trace.ykb" : YK_CORO_DIR "/coro_trace.ykn");
    auto* task = start(space, "entry", nullptr, 0, "coro_trace");
    HOST_REQUIRE(callInt(space, "coro_trace", "log") == 123);
    cancel(space, task);
    HOST_REQUIRE(callInt(space, "coro_trace", "log") == 12356);
    task = start(space, "entry", nullptr, 0, "coro_trace");
    HOST_REQUIRE(callInt(space, "coro_trace", "log") == 123);
    finish(space, task);
    HOST_REQUIRE(callInt(space, "coro_trace", "log") == 123456 && intResult(space, task) == 9);
    HOST_REQUIRE(ykrt_coro_release(space, task) == YK_OK);
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
}

void checkValues(YkSpace* space) {
    int32_t n = 10;
    auto* task = start(space, "aggregate", &n, sizeof(n));
    finish(space, task);
    Parcel parcel{};
    HOST_REQUIRE(ykrt_coro_result(space, task, &parcel, sizeof(parcel)) == YK_OK);
    HOST_EXPECT(parcel.n == 11 && parcel.text && std::string(yk_string_data(parcel.text), yk_string_len(parcel.text)) == "first-10/loaded-10/tag-10", "aligned input, conditional GC roots and parent/host results");
    HOST_REQUIRE(ykrt_coro_release(space, task) == YK_OK);

    task = start(space, "missing");
    HOST_EXPECT(state(space, task) == YK_TASK_READY, "a nullable reference can suspend");
    finish(space, task);
    YkString* value = reinterpret_cast<YkString*>(&n);
    HOST_REQUIRE(ykrt_coro_result(space, task, &value, sizeof(value)) == YK_OK);
    HOST_EXPECT(value == nullptr, "null returned normally");
    HOST_REQUIRE(ykrt_coro_release(space, task) == YK_OK);

    task = start(space, "witness", &n, sizeof(n));
    finish(space, task);
    HOST_EXPECT(intResult(space, task) == 7, "generic type witness survives collection and resume");
    HOST_REQUIRE(ykrt_coro_release(space, task) == YK_OK);

    task = start(space, "indirectChain");
    HOST_REQUIRE(state(space, task) == YK_TASK_READY);
    finish(space, task);
    HOST_EXPECT(intResult(space, task) == 11, "nullable local reference and inherited generic dispatch");
    HOST_REQUIRE(ykrt_coro_release(space, task) == YK_OK);

    task = start(space, "nestedCallback", &n, sizeof(n));
    for (int i = 0; i < 4; ++i) {
        HOST_REQUIRE(state(space, task) == YK_TASK_READY);
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
        HOST_REQUIRE(ykrt_coro_step(space, task) == YK_OK);
    }
    HOST_EXPECT(intResult(space, task) == 13, "generic property returns a nullable suspend closure across backend boundaries");
    HOST_REQUIRE(ykrt_coro_release(space, task) == YK_OK);

    task = start(space, "callbacks", &n, sizeof(n));
    finish(space, task);
    HOST_EXPECT(intResult(space, task) == 39, "suspend function values, bound references, SAM, local function and shared mutable capture");
    HOST_REQUIRE(ykrt_coro_release(space, task) == YK_OK);
    HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
}

int32_t outcome(YkSpace* space) {
    return callInt(space, "coro_ui", "outcome");
}

// 文件和内存映像共用握手。短表、缺失服务与缺少协程操作均不能绑定实验映像
void checkImageContract() {
    const std::filesystem::path io(YK_CORO_DIR "/coro_io.ykn");
    HMODULE image = LoadLibraryW(io.c_str());
    HOST_REQUIRE(image);
    auto getDesc = reinterpret_cast<YkGetModuleDescFn>(GetProcAddress(image, "yk_get_module_desc"));
    HOST_REQUIRE(getDesc);
    YkCoroRuntimeApi api{};
    auto& base = api.base;
    base.abi_version = YK_CORO_ABI_VERSION;
    base.table_size = sizeof(base);
    base.rt_memcpy = std::memcpy;
    base.rt_memset = std::memset;
    base.runtime_token = &base;
    HOST_REQUIRE(!getDesc(&base));
    base.table_size = sizeof(api);
    HOST_REQUIRE(!getDesc(&base));
    base.type_context = yk_type_context;
    base.compose_context = yk_compose_context;
    base.owner_context = yk_owner_context;
    base.project_context = yk_project_context;
    base.bind_context = yk_bind_context;
    base.aot_alloc_context = yk_aot_alloc_context;
    base.nullable_context = yk_nullable_context;
    HOST_REQUIRE(!getDesc(&base));
    HOST_REQUIRE(FreeLibrary(image));

    auto* space = newAotSpace();
    for (const auto& file : {io, std::filesystem::path(YK_CORO_DIR "/coro_ui.ykn")}) {
        auto bytes = readBytes(file);
        HOST_REQUIRE(yk_space_load_module(space, bytes.data(), bytes.size(), nullptr, 0) == YK_OK);
    }
    checkValues(space);
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
}

void checkWriteback(YkSpace* space) {
    HOST_EXPECT(callInt(space, "coro_ui", "localTarget") == 79, "reassigning a variable must not redirect inline writeback");
    for (bool stopped : {true, false}) {
        auto* task = start(space, "heldTarget");
        HOST_EXPECT(outcome(space) == 12, "getter runs before the suspending index");
        HOST_REQUIRE(callInt(space, "coro_ui", "replaceTarget") == 9);
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK && ykrt_coro_step(space, task) == YK_OK);
        HOST_EXPECT(outcome(space) == 1234, "container and index are evaluated once");
        if (stopped) {
            cancel(space, task);
            HOST_EXPECT(outcome(space) == 123449, "cancel writes to the originally selected container");
        } else {
            finish(space, task);
            HOST_EXPECT(outcome(space) == 1234579 && intResult(space, task) == 79, "return writes to the originally selected container");
            HOST_REQUIRE(ykrt_coro_release(space, task) == YK_OK);
        }
    }

    for (bool stopped : {true, false}) {
        auto* task = start(space, "heldField");
        HOST_REQUIRE(callInt(space, "coro_ui", "updateSibling") == 9);
        if (stopped) {
            cancel(space, task);
            HOST_EXPECT(outcome(space) == 49, "cancel preserves independently modified siblings of a nested value");
        } else {
            finish(space, task);
            HOST_EXPECT(outcome(space) == 79 && intResult(space, task) == 79, "return preserves independently modified siblings of a nested value");
            HOST_REQUIRE(ykrt_coro_release(space, task) == YK_OK);
        }
    }

    uint8_t present = 0;
    auto* task = start(space, "optionalTarget", &present, sizeof(present));
    HOST_EXPECT(state(space, task) == YK_TASK_DONE && intResult(space, task) == 0 && outcome(space) == 10, "null receiver skips arguments and setter");
    HOST_REQUIRE(ykrt_coro_release(space, task) == YK_OK);
    present = 1;
    task = start(space, "optionalTarget", &present, sizeof(present));
    HOST_REQUIRE(outcome(space) == 12);
    cancel(space, task);
    HOST_EXPECT(outcome(space) == 121, "cancellation in the argument has not registered the setter");
    task = start(space, "optionalTarget", &present, sizeof(present));
    HOST_REQUIRE(ykrt_coro_step(space, task) == YK_OK && outcome(space) == 1234);
    cancel(space, task);
    HOST_EXPECT(outcome(space) == 123464, "nullable receiver writes once after its own defer, before caller cleanup");
    task = start(space, "optionalTarget", &present, sizeof(present));
    finish(space, task);
    HOST_EXPECT(outcome(space) == 1234567 && intResult(space, task) == 7, "nullable setter runs once without re-reading the receiver");
    HOST_REQUIRE(ykrt_coro_release(space, task) == YK_OK);

    task = start(space, "resultTarget");
    cancel(space, task);
    HOST_EXPECT(outcome(space) == 44, "cancel rewraps the modified Ok payload");
    task = start(space, "resultTarget");
    finish(space, task);
    HOST_EXPECT(outcome(space) == 457 && intResult(space, task) == 7, "return rewraps the modified Ok payload");
    HOST_REQUIRE(ykrt_coro_release(space, task) == YK_OK);
}

void checkControl(YkSpace* space) {
    auto* task = start(space, "sequence");
    for (int code : {1, 121, 12123, 1212345}) {
        HOST_EXPECT(outcome(space) == code, "source evaluation order at each suspension");
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
        HOST_REQUIRE(ykrt_coro_step(space, task) == YK_OK);
    }
    HOST_EXPECT(outcome(space) == 12123456 && intResult(space, task) == 10, "no replay in loop or argument list");
    HOST_REQUIRE(ykrt_coro_release(space, task) == YK_OK);

    HOST_REQUIRE(callInt(space, "coro_ui", "orderedSync") == 11);
    task = start(space, "ordered");
    finish(space, task);
    HOST_EXPECT(intResult(space, task) == 1161 && outcome(space) == 3, "earlier arguments retain their original values while later expressions reassign their sources");
    HOST_REQUIRE(ykrt_coro_release(space, task) == YK_OK);
    task = start(space, "ordered");
    cancel(space, task);
    HOST_EXPECT(outcome(space) == 3, "cleanup sees the current binding, independent of earlier argument values");

    task = start(space, "earlyReturn");
    HOST_REQUIRE(outcome(space) == 12);
    cancel(space, task);
    HOST_EXPECT(outcome(space) == 12674, "cancel applies nested use, defer and writeback to the original lvalue");
    task = start(space, "earlyReturn");
    finish(space, task);
    HOST_EXPECT(outcome(space) == 123674 && intResult(space, task) == 9, "nonlocal return cleans exactly once without replaying receiver selection");
    HOST_REQUIRE(ykrt_coro_release(space, task) == YK_OK);

    task = start(space, "adjust");
    HOST_REQUIRE(outcome(space) == 1);
    cancel(space, task);
    HOST_EXPECT(outcome(space) == 14, "suspend inline receiver written back after its cleanup");
    task = start(space, "adjust");
    finish(space, task);
    HOST_EXPECT(outcome(space) == 157 && intResult(space, task) == 7, "return value precedes defer and receiver writeback");
    HOST_REQUIRE(ykrt_coro_release(space, task) == YK_OK);

    task = start(space, "exitLoop");
    HOST_EXPECT(outcome(space) == 3, "continue already left the inner scope");
    cancel(space, task);
    HOST_EXPECT(outcome(space) == 321, "cancel during do-while condition does not replay consumed or unreached defer");

    for (uint8_t first : {1, 0}) {
        task = start(space, "registration", &first, sizeof(first));
        HOST_EXPECT(outcome(space) == 0, "suspension retains active cleanup");
        cancel(space, task);
        HOST_EXPECT(outcome(space) == (first ? 1 : 31), "only reached registration points participate");
    }

    task = start(space, "writeBack");
    cancel(space, task);
    HOST_EXPECT(outcome(space) == 84, "cancelled inline writeback is visible to the outer cleanup");
    task = start(space, "writeBack");
    finish(space, task);
    HOST_EXPECT(outcome(space) == 987 && intResult(space, task) == 7, "normal inline writeback and body effects");
    HOST_REQUIRE(ykrt_coro_release(space, task) == YK_OK);
}

void checkOutcomes(YkSpace* space) {
    const auto before = stats(space);
    auto* task = start(space, "zeroValue");
    HOST_REQUIRE(state(space, task) == YK_TASK_DONE && intResult(space, task) == 0);
    HOST_REQUIRE(ykrt_coro_release(space, task) == YK_OK);
    HOST_EXPECT(stats(space).frames_allocated == before.frames_allocated, "immediate zero is a normal result with no continuation");

    task = start(space, "unitValue");
    HOST_REQUIRE(state(space, task) == YK_TASK_READY && ykrt_coro_result(space, task, nullptr, 0) == YK_ERR_DENIED);
    finish(space, task);
    HOST_REQUIRE(ykrt_coro_result(space, task, nullptr, 0) == YK_OK);
    HOST_REQUIRE(ykrt_coro_release(space, task) == YK_OK);

    task = start(space, "callbackValue");
    finish(space, task);
    YkClosure* closure = nullptr;
    HOST_REQUIRE(ykrt_coro_result(space, task, &closure, sizeof(closure)) == YK_OK && closure);
    const char* param = "Int";
    const YkHostFuncSig sig{0u, 1u, &param, "Int"};
    int32_t arg = 2;
    int32_t out = -1;
    HOST_EXPECT(yk_closure_call(space, closure, &sig, &arg, &out) == YK_ERR_INVALID_ARG && out == -1, "a suspend closure cannot enter through the ordinary ABI");
    HOST_REQUIRE(lastError(space).find("closure signature mismatch") != std::string::npos);
    HOST_REQUIRE(ykrt_coro_release(space, task) == YK_OK);

    task = start(space, "neverReturns");
    HOST_REQUIRE(state(space, task) == YK_TASK_READY);
    cancel(space, task);
    HOST_REQUIRE(outcome(space) == 9);
    task = start(space, "neverReturns");
    HOST_REQUIRE(ykrt_coro_step(space, task) == YK_ERR_PANIC && state(space, task) == YK_TASK_PANICKED);
    HOST_EXPECT(lastError(space).find("stop after yield") != std::string::npos && outcome(space) == 0, "a Nothing call can suspend before panic and skips deferred code");
    HOST_REQUIRE(ykrt_coro_release(space, task) == YK_OK);
}

void checkPanic(YkSpace* space) {
    for (uint8_t inCleanup : {0, 1}) {
        auto* task = start(space, "cleanupPanic", &inCleanup, sizeof(inCleanup));
        if (inCleanup)
            HOST_REQUIRE(ykrt_coro_cancel(space, task) == YK_OK);
        HOST_REQUIRE(ykrt_coro_step(space, task) == YK_ERR_PANIC);
        HOST_EXPECT(lastError(space).find(inCleanup ? "cleanup failed" : "body failed") != std::string::npos, "panic text preserved");
        HOST_EXPECT(state(space, task) == YK_TASK_PANICKED && ykrt_coro_result(space, task, nullptr, 0u) == YK_ERR_PANIC, "panic is terminal");
        HOST_EXPECT(outcome(space) == (inCleanup ? 43 : 0), "panic stops the entire pending cleanup chain");
        HOST_REQUIRE(ykrt_coro_release(space, task) == YK_OK);
    }
}

void checkDepth(YkSpace* space) {
    // 非压力运行中的深度大于宿主栈容纳的调用层数，压力时每分配一帧都要重新标记整条链
    const bool stress = yk_space_get_gc_stress(space) != 0;
    int32_t n = stress ? 64 : 100000;
    uint32_t steps = 0;
    for (bool cancelling : {false, true}) {
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
        YkGcStats before{}, waiting{}, after{};
        yk_gc_stats(space, &before);
        auto* task = start(space, "deep", &n, sizeof(n));
        HOST_REQUIRE(ykrt_coro_pump(space, n, &steps) == YK_OK && steps == static_cast<uint32_t>(n));
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
        yk_gc_stats(space, &waiting);
        HOST_EXPECT(waiting.live_objects == before.live_objects + n + 1u, "one reachable frame per suspended depth");
        HOST_REQUIRE(outcome(space) == 0);
        auto prior = stats(space);
        if (cancelling)
            HOST_REQUIRE(ykrt_coro_cancel(space, task) == YK_OK);
        HOST_REQUIRE(ykrt_coro_step(space, task) == YK_OK);
        HOST_EXPECT(cancelling ? state(space, task) == YK_TASK_CANCELLED : intResult(space, task) == n, "terminal state after deep unwind");
        HOST_EXPECT(outcome(space) == n + 1 && stats(space).resumes - prior.resumes == static_cast<uint64_t>(n) + 1u, "unwind and clean the entire chain in one host turn");
        HOST_REQUIRE(ykrt_coro_release(space, task) == YK_OK);
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
        yk_gc_stats(space, &after);
        HOST_EXPECT(after.live_objects == before.live_objects, "resumed frames reclaimed");
    }

    n = stress ? 512 : 100000;
    auto* task = start(space, "many", &n, sizeof(n));
    HOST_REQUIRE(ykrt_coro_pump(space, n, &steps) == YK_OK && steps == static_cast<uint32_t>(n));
    HOST_EXPECT(intResult(space, task) == n, "bounded stack across repeated suspensions");
    HOST_REQUIRE(ykrt_coro_release(space, task) == YK_OK);
}

} // namespace

int runCoroutineExecutionTests() {
    int before = hosttest::failures();
    checkDeepValue();
    checkImageContract();
    for (bool uiVm : {true, false}) {
        checkPlugin(uiVm);
        for (bool ioVm : {true, false}) {
            std::cerr << "[coroutine] control and values " << (uiVm ? "VM" : "AOT") << " -> " << (ioVm ? "VM" : "AOT") << "\n";
            auto* space = loadPair(uiVm, ioVm);
            checkValues(space);
            if (uiVm == ioVm) {
                checkControl(space);
                checkWriteback(space);
                checkOutcomes(space);
                checkPanic(space);
                checkDepth(space);
            }
            HOST_EXPECT(!stats(space).active && !stats(space).tickets, "all tasks and tickets settled");
            HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
        }
    }
    return hosttest::failures() - before;
}
