#include "host_groups.h"
#include "coroutine_support.hpp"
#include "core/module_instance.h"

#include <initializer_list>
#include <string_view>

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
    HOST_REQUIRE(bind_test_steps(space) == YK_OK);
    std::string source = "@Native(\"steps.pause\") internal suspend fun pauseNow()\ninternal struct Nest0(internal val value: String)\n";
    std::string body = "    val v0 = Nest0(\"value-\" + n)\n";
    std::string path = ".value";
    for (int i = 1; i <= 70; ++i) {
        auto now = std::to_string(i);
        auto prev = std::to_string(i - 1);
        source += "internal struct Nest" + now + "(internal val value: Nest" + prev + ")\n";
        body += "    val v" + now + " = Nest" + now + "(v" + prev + ")\n";
        path += ".value";
    }
    source += "internal suspend fun nested(n: Int): Nest70 {\n" + body + "    pauseNow()\n    return v70\n}\n";
    source += "public suspend fun entry(n: Int): Int {\n    val value = nested(n)\n    pauseNow()\n    return value" + path + ".length\n}\n";
    HOST_REQUIRE(loadVm(space, "deepvalue", source) == YK_OK);
    int32_t n = 27;
    auto* task = start(space, "entry", {"Int"}, "Int", &n, sizeof(n), "deepvalue");
    HOST_REQUIRE(state(space, task) == YK_TASK_READY);
    finish(space, task);
    HOST_REQUIRE(intResult(space, task) == 8);
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
}

// context 插件在逻辑 HIR 层织入提供者、入口与退出调用。函数引用捕获隐藏实参且只求值一次
void checkPlugin(bool vm) {
    auto* space = vm ? newVmSpace() : newAotSpace();
    HOST_REQUIRE(bind_test_steps(space) == YK_OK);
    loadImage(space, vm ? YK_CORO_DIR "/coro_trace.ykb" : YK_CORO_DIR "/coro_trace.ykn");
    auto check = [&](const char* entry, int32_t expected) {
        auto* task = start(space, entry, {}, "Int", nullptr, 0, "coro_trace");
        HOST_REQUIRE(callInt(space, "coro_trace", "log") == 123);
        cancel(space, task);
        HOST_REQUIRE(callInt(space, "coro_trace", "log") == 12356);
        task = start(space, entry, {}, "Int", nullptr, 0, "coro_trace");
        HOST_REQUIRE(callInt(space, "coro_trace", "log") == 123);
        finish(space, task);
        HOST_REQUIRE(callInt(space, "coro_trace", "log") == 123456 && intResult(space, task) == expected);
        HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
    };
    check("entry", 9);
    // 虚调用沿派生接口、委托转发和 SAM 桥传播同一上下文，默认实参仍从接收者读取
    check("dispatch", 18);
    // 守卫只比较源码实参，两个接收者和隐藏上下文都不能参与。短路时只有插件的退出钩子生效
    check("extension", 15);
    auto* task = start(space, "shortcut", {}, "Int", nullptr, 0, "coro_trace");
    HOST_REQUIRE(state(space, task) == YK_TASK_DONE && intResult(space, task) == 42);
    HOST_REQUIRE(callInt(space, "coro_trace", "log") == 126);
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
    // 只有外层调用提供一次上下文，虚 getter 和写回 setter 均经挂起闭包取得同一份上下文
    task = start(space, "writeback", {}, "Int", nullptr, 0, "coro_trace");
    HOST_REQUIRE(callInt(space, "coro_trace", "log") == 12263);
    cancel(space, task);
    HOST_REQUIRE(callInt(space, "coro_trace", "log") == 12263266 && callInt(space, "coro_trace", "written") == 3);
    task = start(space, "writeback", {}, "Int", nullptr, 0, "coro_trace");
    HOST_REQUIRE(callInt(space, "coro_trace", "log") == 12263);
    finish(space, task);
    HOST_REQUIRE(callInt(space, "coro_trace", "log") == 122634266 && callInt(space, "coro_trace", "written") == 7);
    HOST_REQUIRE(intResult(space, task) == 7);
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
}

void checkValues(YkSpace* space) {
    int32_t n = 10;
    auto* task = start(space, "aggregate", {"Int"}, "coro_io.Parcel", &n, sizeof(n));
    finish(space, task);
    Parcel parcel{};
    HOST_REQUIRE(yk_task_result(space, task, &parcel, sizeof(parcel)) == YK_OK);
    HOST_EXPECT(parcel.n == 11 && parcel.text && std::string(yk_string_data(parcel.text), yk_string_len(parcel.text)) == "first-10/loaded-10/tag-10", "aligned input, conditional GC roots and parent/host results");
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);

    task = start(space, "missing", {}, "String?");
    HOST_EXPECT(state(space, task) == YK_TASK_READY, "a nullable reference can suspend");
    finish(space, task);
    YkString* value = reinterpret_cast<YkString*>(&n);
    HOST_REQUIRE(yk_task_result(space, task, &value, sizeof(value)) == YK_OK);
    HOST_EXPECT(value == nullptr, "null returned normally");
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);

    task = start(space, "witness", {"Int"}, "Int", &n, sizeof(n));
    finish(space, task);
    HOST_EXPECT(intResult(space, task) == 7, "generic type witness survives collection and resume");
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);

    task = start(space, "indirectChain");
    HOST_REQUIRE(state(space, task) == YK_TASK_READY);
    finish(space, task);
    HOST_EXPECT(intResult(space, task) == 11, "nullable local reference and inherited generic dispatch");
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);

    task = start(space, "extensionOperator");
    for (int i = 0; i < 2; ++i) {
        HOST_REQUIRE(state(space, task) == YK_TASK_READY);
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
        HOST_REQUIRE(yk_task_step(space, task) == YK_OK);
    }
    HOST_EXPECT(intResult(space, task) == 42, "imported operator extension resumes after its argument and body");
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);

    task = start(space, "genericArray");
    HOST_REQUIRE(state(space, task) == YK_TASK_READY);
    finish(space, task);
    HOST_EXPECT(intResult(space, task) == 7, "inline array of shared generic references crosses the call and another suspension");
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);

    task = start(space, "nestedCallback", {"Int"}, "Int", &n, sizeof(n));
    for (int i = 0; i < 4; ++i) {
        HOST_REQUIRE(state(space, task) == YK_TASK_READY);
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
        HOST_REQUIRE(yk_task_step(space, task) == YK_OK);
    }
    HOST_EXPECT(intResult(space, task) == 13, "generic property returns a nullable suspend closure across backend boundaries");
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);

    task = start(space, "inheritedCalls");
    for (int i = 0; i < 3; ++i) {
        HOST_REQUIRE(state(space, task) == YK_TASK_READY);
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
        HOST_REQUIRE(yk_task_step(space, task) == YK_OK);
    }
    HOST_EXPECT(intResult(space, task) == 42, "inherited operator through concrete, delegated and imported interface calls");
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);

    task = start(space, "packedCalls");
    for (int i = 0; i < 5; ++i) {
        HOST_REQUIRE(state(space, task) == YK_TASK_READY);
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
        HOST_REQUIRE(yk_task_step(space, task) == YK_OK);
    }
    HOST_EXPECT(intResult(space, task) == 42, "local, delegated and imported varargs retain their elements through suspension");
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
    cancel(space, start(space, "packedCalls"));

    task = start(space, "packedReferences");
    finish(space, task);
    HOST_EXPECT(intResult(space, task) == 42, "vararg function references accept one packed List across suspension");
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);

    task = start(space, "importedDefaults", {"Int"}, "coro_io.Parcel", &n, sizeof(n));
    for (int i = 0; i < 2; ++i) {
        HOST_REQUIRE(state(space, task) == YK_TASK_READY);
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
        HOST_REQUIRE(yk_task_step(space, task) == YK_OK);
    }
    HOST_REQUIRE(state(space, task) == YK_TASK_DONE && yk_gc_collect(space) == YK_OK);
    HOST_REQUIRE(yk_task_result(space, task, &parcel, sizeof(parcel)) == YK_OK);
    HOST_EXPECT(parcel.n == 18 && parcel.text && std::string(yk_string_data(parcel.text), yk_string_len(parcel.text)) == "received-v-10", "imported default methods preserve aligned values and nested dispatch across suspension");
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
    cancel(space, start(space, "importedDefaults", {"Int"}, "coro_io.Parcel", &n, sizeof(n)));

    task = start(space, "callbacks", {"Int"}, "Int", &n, sizeof(n));
    finish(space, task);
    HOST_EXPECT(intResult(space, task) == 39, "suspend function values, bound references, SAM, local function and shared mutable capture");
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
    HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
}

int32_t outcome(YkSpace* space) {
    return callInt(space, "coro_ui", "outcome");
}

// 对照真实映像中的分派接收者、可空引用、等宽结构体及可空值。只改描述符副本，不改已装载的映像
void checkImageReadSlots(YkSpace* space) {
    bool dispatch = false, nullableRef = false, pointerSizedValue = false, nullableValue = false;
    for (const char* name : {"coro_io", "coro_ui"}) {
        const auto* inst = ykrt_aot_instance_find_active(space, name);
        HOST_REQUIRE(inst && inst->desc);
        const auto* desc = inst->desc;
        for (uint32_t i = 0; i < desc->coro_entry_count; ++i) {
            const auto& entry = desc->coro_entries[i];
            for (uint32_t j = 0; j < entry.count; ++j) {
                auto read = entry.reads[j];
                if (read.kind != YK_CORO_READ_GLOBAL && read.kind != YK_CORO_READ_DISPATCH)
                    continue;
                const auto* slot = ykrt_coro_aot_global(desc, &read);
                HOST_REQUIRE(slot);
                if (read.kind == YK_CORO_READ_DISPATCH)
                    dispatch = true;
                else if (slot->is_ref)
                    nullableRef |= slot->allows_null != 0;
                else {
                    pointerSizedValue |= read.gc_type->kind == YK_TYPE_STRUCT && slot->size == sizeof(void*);
                    nullableValue |= read.gc_type->kind == YK_TYPE_NULLABLE_VALUE;
                }

                auto copy = *slot;
                YkModuleDesc view{};
                view.globals_size = desc->globals_size;
                view.global_slots = &copy;
                view.global_slot_count = 1;
                read.index = 0;
                HOST_REQUIRE(ykrt_coro_aot_global(&view, &read) == &copy);
                copy.is_ref ^= 1u;
                HOST_REQUIRE(!ykrt_coro_aot_global(&view, &read));
                copy.is_ref = slot->is_ref;
                --copy.size;
                HOST_REQUIRE(!ykrt_coro_aot_global(&view, &read));
            }
        }
    }
    HOST_REQUIRE(dispatch && nullableRef && pointerSizedValue && nullableValue);
}

// 文件与内存映像共用一份服务表，版本不符、短表或缺失必需服务时均须拒绝握手
void checkImageContract() {
    const std::filesystem::path io(YK_CORO_DIR "/coro_io.ykn");
    HMODULE image = LoadLibraryW(io.c_str());
    HOST_REQUIRE(image);
    auto getDesc = reinterpret_cast<YkGetModuleDescFn>(GetProcAddress(image, "yk_get_module_desc"));
    HOST_REQUIRE(getDesc);
    YkRuntimeApi api{};
    api.abi_version = YK_RUNTIME_ABI_VERSION;
    api.table_size = sizeof(api);
    api.rt_memcpy = std::memcpy;
    api.rt_memset = std::memset;
    api.runtime_token = &api;
    api.coro_checkpoint = ykrt_coro_aot_checkpoint;
    HOST_REQUIRE(!getDesc(&api));
    api.type_context = yk_type_context;
    api.compose_context = yk_compose_context;
    api.owner_context = yk_owner_context;
    api.project_context = yk_project_context;
    api.bind_context = yk_bind_context;
    api.aot_alloc_context = yk_aot_alloc_context;
    api.nullable_context = yk_nullable_context;
    api.abi_version = YK_RUNTIME_ABI_VERSION - 1;
    HOST_REQUIRE(!getDesc(&api));
    api.abi_version = YK_RUNTIME_ABI_VERSION;
    api.table_size = offsetof(YkRuntimeApi, coro_checkpoint);
    HOST_REQUIRE(!getDesc(&api));
    api.table_size = sizeof(api);
    api.coro_checkpoint = nullptr;
    HOST_REQUIRE(!getDesc(&api));
    HOST_REQUIRE(FreeLibrary(image));

    auto* space = newAotSpace();
    HOST_REQUIRE(bind_test_steps(space) == YK_OK);
    for (const auto& file : {io, std::filesystem::path(YK_CORO_DIR "/coro_ui.ykn")}) {
        auto bytes = readBytes(file);
        HOST_REQUIRE(yk_space_load_module(space, bytes.data(), bytes.size(), nullptr, 0) == YK_OK);
    }
    checkImageReadSlots(space);
    checkValues(space);
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
}

void checkWriteback(YkSpace* space) {
    HOST_EXPECT(callInt(space, "coro_ui", "localTarget") == 79, "reassigning a variable must not redirect inline writeback");
    for (bool stopped : {true, false}) {
        auto* task = start(space, "heldTarget");
        HOST_EXPECT(outcome(space) == 12, "getter runs before the suspending index");
        HOST_REQUIRE(callInt(space, "coro_ui", "replaceTarget") == 9);
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK && yk_task_step(space, task) == YK_OK);
        HOST_EXPECT(outcome(space) == 1234, "container and index are evaluated once");
        if (stopped) {
            cancel(space, task);
            HOST_EXPECT(outcome(space) == 123449, "cancel writes to the originally selected container");
        } else {
            finish(space, task);
            HOST_EXPECT(outcome(space) == 1234579 && intResult(space, task) == 79, "return writes to the originally selected container");
            HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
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
            HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
        }
    }

    uint8_t present = 0;
    auto* task = start(space, "optionalTarget", {"Boolean"}, "Int", &present, sizeof(present));
    HOST_EXPECT(state(space, task) == YK_TASK_DONE && intResult(space, task) == 0 && outcome(space) == 10, "null receiver skips arguments and setter");
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
    present = 1;
    task = start(space, "optionalTarget", {"Boolean"}, "Int", &present, sizeof(present));
    HOST_REQUIRE(outcome(space) == 12);
    cancel(space, task);
    HOST_EXPECT(outcome(space) == 121, "cancellation in the argument has not registered the setter");
    task = start(space, "optionalTarget", {"Boolean"}, "Int", &present, sizeof(present));
    HOST_REQUIRE(yk_task_step(space, task) == YK_OK && outcome(space) == 1234);
    cancel(space, task);
    HOST_EXPECT(outcome(space) == 123464, "nullable receiver writes once after its own defer, before caller cleanup");
    task = start(space, "optionalTarget", {"Boolean"}, "Int", &present, sizeof(present));
    finish(space, task);
    HOST_EXPECT(outcome(space) == 1234567 && intResult(space, task) == 7, "nullable setter runs once without re-reading the receiver");
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);

    task = start(space, "resultTarget");
    cancel(space, task);
    HOST_EXPECT(outcome(space) == 44, "cancel rewraps the modified Ok payload");
    task = start(space, "resultTarget");
    finish(space, task);
    HOST_EXPECT(outcome(space) == 457 && intResult(space, task) == 7, "return rewraps the modified Ok payload");
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
}

void checkControl(YkSpace* space) {
    auto* task = start(space, "sequence");
    for (int code : {1, 121, 12123, 1212345}) {
        HOST_EXPECT(outcome(space) == code, "source evaluation order at each suspension");
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
        HOST_REQUIRE(yk_task_step(space, task) == YK_OK);
    }
    HOST_EXPECT(outcome(space) == 12123456 && intResult(space, task) == 10, "no replay in loop or argument list");
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);

    HOST_REQUIRE(callInt(space, "coro_ui", "orderedSync") == 11);
    task = start(space, "ordered");
    finish(space, task);
    HOST_EXPECT(intResult(space, task) == 1161 && outcome(space) == 3, "earlier arguments retain their original values while later expressions reassign their sources");
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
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
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);

    task = start(space, "adjust");
    HOST_REQUIRE(outcome(space) == 1);
    cancel(space, task);
    HOST_EXPECT(outcome(space) == 14, "suspend inline receiver written back after its cleanup");
    task = start(space, "adjust");
    finish(space, task);
    HOST_EXPECT(outcome(space) == 157 && intResult(space, task) == 7, "return value precedes defer and receiver writeback");
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);

    task = start(space, "exitLoop", {}, "Unit");
    HOST_EXPECT(outcome(space) == 3, "continue already left the inner scope");
    cancel(space, task);
    HOST_EXPECT(outcome(space) == 321, "cancel during do-while condition does not replay consumed or unreached defer");

    for (uint8_t first : {1, 0}) {
        task = start(space, "registration", {"Boolean"}, "Unit", &first, sizeof(first));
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
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
}

void checkOutcomes(YkSpace* space) {
    const auto before = stats(space);
    auto* task = start(space, "zeroValue");
    HOST_REQUIRE(state(space, task) == YK_TASK_DONE && intResult(space, task) == 0);
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
    HOST_EXPECT(stats(space).frames_allocated == before.frames_allocated, "immediate zero is a normal result with no continuation");

    task = start(space, "unitValue", {}, "Unit");
    HOST_REQUIRE(state(space, task) == YK_TASK_READY && yk_task_result(space, task, nullptr, 0) == YK_ERR_DENIED);
    finish(space, task);
    HOST_REQUIRE(yk_task_result(space, task, nullptr, 0) == YK_OK);
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);

    task = start(space, "callbackValue", {}, "SuspendFn(Int)->Int");
    finish(space, task);
    YkClosure* closure = nullptr;
    HOST_REQUIRE(yk_task_result(space, task, &closure, sizeof(closure)) == YK_OK && closure);
    const char* param = "Int";
    const YkHostFuncSig sig{0u, 1u, &param, "Int"};
    int32_t arg = 2;
    int32_t out = -1;
    HOST_EXPECT(yk_closure_call(space, closure, &sig, &arg, &out) == YK_ERR_INVALID_ARG && out == -1, "a suspend closure cannot enter through the ordinary ABI");
    HOST_REQUIRE(lastError(space).find("closure signature mismatch") != std::string::npos);
    YkTask* child = nullptr;
    HOST_REQUIRE(yk_closure_start(space, closure, &sig, &arg, sizeof(arg) - 1, &child) == YK_ERR_INVALID_ARG && !child);
    HOST_REQUIRE(yk_closure_start(space, closure, &sig, &arg, sizeof(arg), &child) == YK_OK && state(space, child) == YK_TASK_READY);
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
    finish(space, child);
    HOST_REQUIRE(intResult(space, child) == 3 && yk_task_release(space, child) == YK_OK);

    task = start(space, "neverReturns");
    HOST_REQUIRE(state(space, task) == YK_TASK_READY);
    cancel(space, task);
    HOST_REQUIRE(outcome(space) == 9);
    task = start(space, "neverReturns");
    HOST_REQUIRE(yk_task_step(space, task) == YK_ERR_PANIC && state(space, task) == YK_TASK_PANICKED);
    HOST_EXPECT(lastError(space).find("stop after yield") != std::string::npos && outcome(space) == 0, "a Nothing call can suspend before panic and skips deferred code");
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
}

// 钩子内核对借用的源码信息，同时覆盖活动帧和仍在等待的调用者
void expectPanicTrace(YkSpace* space, YkTask* task, std::initializer_list<YkStackFrameInfo> expected, YkStatus stepStatus = YK_ERR_PANIC) {
    struct Trace {
        std::initializer_list<YkStackFrameInfo> frames;
        int calls = 0;
        bool matched = false;
    } trace{expected};
    auto hook = [](YkSpace*, const char*, const YkStackFrameInfo* frames, uint32_t count, void* data) noexcept {
        auto& log = *static_cast<Trace*>(data);
        ++log.calls;
        if (count != log.frames.size())
            return;
        for (const auto& frame : log.frames) {
            if (!frames->func_name || frames->func_name != std::string_view(frame.func_name) || !frames->file || !std::string_view(frames->file).ends_with(frame.file) || frames->line != frame.line)
                return;
            ++frames;
        }
        log.matched = true;
    };
    HOST_REQUIRE(yk_space_set_panic_hook(space, hook, &trace) == YK_OK);
    HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
    HOST_REQUIRE(yk_task_step(space, task) == stepStatus);
    HOST_REQUIRE(yk_space_set_panic_hook(space, nullptr, nullptr) == YK_OK);
    HOST_EXPECT(trace.calls == 1 && trace.matched, "panic reports the exact source stack across suspension");
}

YkStatus reenterDuringRead(YkSpace* space, void*, void*, void* ret) {
    YkStatus status;
    callInt(space, "reentry", "fail", &status);
    if (status != YK_ERR_PANIC)
        return YK_ERR_INVALID_ARG;
    *static_cast<int32_t*>(ret) = 20;
    return YK_OK;
}

// 两次重入均由内层宿主入口接住 panic。第一次尚在转换异步结果，第二次已恢复并执行到新的原生调用
void checkReentryPanic() {
    auto* space = newVmSpace();
    HOST_REQUIRE(bind_test_steps(space) == YK_OK);
    YkAsyncToken* token = nullptr;
    HOST_REQUIRE(yk_async_create(space, nullptr, nullptr, &token) == YK_OK);
    uint64_t id = yk_async_id(token);
    auto read = [](YkSpace* owner, void* data, YkSuspendCall* call, void*, void* ret) {
        auto ticket = *static_cast<uint64_t*>(data);
        return ticket ? yk_suspend_await(call, ticket, reenterDuringRead) : reenterDuringRead(owner, nullptr, nullptr, ret);
    };
    const YkHostFuncSig sig{0u, 0u, nullptr, "Int"};
    HOST_REQUIRE(yk_space_bind_suspend(space, "trace.read", read, &id, nullptr, &sig) == YK_OK);
    const char* source = R"(@Native("trace.read") internal suspend fun read(): Int
@Native("steps.pause") internal suspend fun pauseNow()
public fun fail(): Int = panic("nested")
internal suspend fun child(): Int {
    val value = read()
    pauseNow()
    return value + read()
}
public suspend fun outer(): Int = child() + 1
)";
    HOST_REQUIRE(loadVm(space, "reentry", source) == YK_OK);
    auto* task = start(space, "outer", {}, "Int", nullptr, 0, "reentry");
    id = 0;
    HOST_REQUIRE(yk_async_post(token, nullptr, nullptr) == YK_OK);
    yk_async_release(token);
    expectPanicTrace(space, task, {{"fail", "reentry.yk", 3}, {"child", "reentry.yk", 5}, {"outer", "reentry.yk", 9}}, YK_OK);
    HOST_REQUIRE(state(space, task) == YK_TASK_READY);
    expectPanicTrace(space, task, {{"fail", "reentry.yk", 3}, {"child", "reentry.yk", 7}, {"outer", "reentry.yk", 9}}, YK_OK);
    HOST_REQUIRE(intResult(space, task) == 41 && yk_task_release(space, task) == YK_OK);
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
}

void checkPanic(YkSpace* space) {
    for (uint8_t inCleanup : {0, 1}) {
        auto* task = start(space, "cleanupPanic", {"Boolean"}, "Unit", &inCleanup, sizeof(inCleanup));
        if (inCleanup)
            HOST_REQUIRE(yk_task_cancel(space, task) == YK_OK);
        expectPanicTrace(space, task, {{"cleanupLeaf", "Control.yk", inCleanup ? 106 : 110}, {"cleanupPanic", "Control.yk", 116}});
        HOST_EXPECT(lastError(space).find(inCleanup ? "cleanup failed" : "body failed") != std::string::npos, "panic text preserved");
        HOST_EXPECT(state(space, task) == YK_TASK_PANICKED && yk_task_result(space, task, nullptr, 0u) == YK_ERR_PANIC, "panic is terminal");
        HOST_EXPECT(outcome(space) == (inCleanup ? 43 : 0), "panic stops the entire pending cleanup chain");
        HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
    }

    // 两层递归停在同一个调用点。主动清空计数器，让最内层取消清理失败
    int32_t n = 3;
    auto* task = start(space, "deep", {"Int"}, "Int", &n, sizeof(n));
    uint32_t steps = 0;
    HOST_REQUIRE(yk_space_pump(space, 2, &steps) == YK_OK && steps == 2 && outcome(space) == 1);
    const YkHostFuncSig clear{0u, 0u, nullptr, "Unit"};
    HOST_REQUIRE(yk_space_call(space, "coro_ui", "clear", &clear, nullptr, nullptr) == YK_OK);
    HOST_REQUIRE(yk_task_cancel(space, task) == YK_OK);
    expectPanicTrace(space, task, {{"deep", "Control.yk", 36}, {"deep", "Control.yk", 41}, {"deep", "Control.yk", 41}});
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
}

void checkCompletionPanic(YkSpace* space) {
    // 空载荷使 steps.wait 在恢复前转换失败，此时活动栈为空，仍需保留最内层等待位置
    YkAsyncToken* token = nullptr;
    HOST_REQUIRE(yk_async_create(space, nullptr, nullptr, &token) == YK_OK);
    uint64_t id = yk_async_id(token);
    auto* task = start(space, "displayResult", {"ULong"}, "Int", &id, sizeof(id));
    HOST_REQUIRE(yk_async_post(token, nullptr, nullptr) == YK_OK);
    yk_async_release(token);
    expectPanicTrace(space, task, {{"fetch", "Download.yk", 22}, {"displayResult", "Ui.yk", 13}});
    HOST_EXPECT(lastError(space).find("asynchronous result conversion failed") != std::string::npos, "conversion failure reaches panic hook");
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);

    // 第二次等待必须替换第一次的调用位置。尾部直接返回等待值的函数仍占一帧
    YkAsyncToken* next = nullptr;
    HOST_REQUIRE(yk_async_create(space, nullptr, nullptr, &token) == YK_OK);
    HOST_REQUIRE(yk_async_create(space, nullptr, nullptr, &next) == YK_OK);
    uint64_t args[] = {yk_async_id(token), yk_async_id(next)};
    task = start(space, "twoWaits", {"ULong", "ULong"}, "Long", args, sizeof(args));
    int64_t value = 1;
    HOST_REQUIRE(yk_async_post(token, &value, nullptr) == YK_OK);
    yk_async_release(token);
    HOST_REQUIRE(yk_task_step(space, task) == YK_OK && state(space, task) == YK_TASK_WAITING);
    HOST_REQUIRE(yk_async_post(next, nullptr, nullptr) == YK_OK);
    yk_async_release(next);
    expectPanicTrace(space, task, {{"waitOnly", "Wait.yk", 3}, {"twoWaits", "Wait.yk", 7}});
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
}

struct PauseObservation {
    int before;
    int cancelled;
};

// 每个挂起点分别取消一次，再正常跑到底。两条路径在每次恢复前均强制收集
void checkEveryPause(YkSpace* space, const char* name, std::initializer_list<PauseObservation> pauses, int completed, int result, void (*after)(YkSpace*) = nullptr) {
    for (size_t stop = 0; stop <= pauses.size(); ++stop) {
        auto* task = start(space, name);
        size_t index = 0;
        for (const auto& point : pauses) {
            HOST_EXPECT(state(space, task) == YK_TASK_READY && outcome(space) == point.before, name);
            if (index++ == stop) {
                cancel(space, task);
                HOST_EXPECT(outcome(space) == point.cancelled, name);
                break;
            }
            HOST_REQUIRE(yk_gc_collect(space) == YK_OK && yk_task_step(space, task) == YK_OK);
        }
        if (stop == pauses.size()) {
            HOST_EXPECT(state(space, task) == YK_TASK_DONE && outcome(space) == completed && intResult(space, task) == result, name);
            HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
        }
        if (after)
            after(space);
    }
}

void checkFlow(YkSpace* space) {
    checkEveryPause(space, "boundReferences", {{1, 19}, {12, 129}, {123, 1239}, {1234, 12349}, {12344, 123449}}, 123449, 131);
    checkEveryPause(space, "forwardedDefaults", {{1, 17}, {12, 127}}, 127, 712);
    checkEveryPause(space, "branches", {{1, 1}, {123, 123}, {12345, 12345}, {1234567, 1234567}}, 12345678, 9);
    checkEveryPause(space, "labelledLoops", {{0, 219}, {21, 21229}, {212, 212429}}, 212429, 21242);
    checkEveryPause(space, "repeatCondition", {{12, 1279}, {12, 12579}, {1253, 125379}}, 125379, 12537);
    checkEveryPause(space, "repeatEarlyCondition", {{12, 1279}, {1253, 125379}, {125373, 125373879}}, 125373879, 12537387);
    checkEveryPause(space, "propagateNull", {{1, 1678}, {126783, 126783}}, 1267834, 3);
    checkEveryPause(space, "propagateError", {{1, 1674}}, 12674, 5);
    checkEveryPause(space, "namedDefaults", {{1, 17}, {123, 1237}, {1234, 12347}, {12345, 123457}}, 123457, 3207);
    checkEveryPause(space, "localDefaults", {{1, 17}, {12, 127}}, 1247, 44);
    checkEveryPause(space, "inheritedDefaultScope", {{1, 19}, {121, 1219}}, 12129, 42);
    checkEveryPause(space, "nestedDefaultCleanup", {{1, 1349}}, 12349, 1);
    checkEveryPause(space, "genericWriteback", {{2, 23}, {23, 2364}}, 23466, 36);
    checkEveryPause(space, "namedVararg", {{1, 19}, {12, 129}}, 129, 12);
    checkEveryPause(space, "namedAfterVararg", {{1, 19}, {12, 129}, {123, 1239}}, 1239, 12);
    checkEveryPause(space, "boundAfterVararg", {{1, 19}, {12, 129}, {124, 1249}}, 1249, 123);
    checkEveryPause(space, "spreadBeforeLambda", {{1, 19}, {12, 129}, {123, 1239}, {1234, 12349}}, 12349, 12234);
    checkEveryPause(space, "genericAliasCase", {{1, 19}, {12, 129}, {123, 1239}, {1234, 12349}}, 12349, 8);

    HOST_EXPECT(callInt(space, "coro_ui", "sliceSync") == 28, "a synchronous assignment keeps the selected slice");
    checkEveryPause(space, "sliceAssignment", {{0, 18}, {8, 828}}, 827, 27);
    checkEveryPause(space, "sliceReceiver", {{0, 18}, {0, 48}}, 878, 78);
    HOST_REQUIRE(yk_space_set_external_enabled(space, 1) == YK_OK);
    checkEveryPause(space, "pinnedScope", {{0, 59}, {1, 159}}, 159, 25, [](YkSpace* owner) {
        YkStatus status;
        callInt(owner, "coro_ui", "afterClose", &status);
        HOST_EXPECT(status == YK_ERR_PANIC && lastError(owner).find("MemScope has already been closed") != std::string::npos, "normal exit and cancellation close a pinned scope");
    });
    HOST_REQUIRE(yk_space_set_external_enabled(space, 0) == YK_OK);

    for (bool cancelling : {false, true}) {
        auto* task = start(space, "panicOnClose");
        HOST_REQUIRE(state(space, task) == YK_TASK_READY && outcome(space) == 1);
        if (cancelling)
            HOST_REQUIRE(yk_task_cancel(space, task) == YK_OK);
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK && yk_task_step(space, task) == YK_ERR_PANIC);
        HOST_EXPECT(lastError(space).find("resource close failed") != std::string::npos, "close preserves its panic");
        HOST_EXPECT(state(space, task) == YK_TASK_PANICKED && outcome(space) == (cancelling ? 156 : 1256), "a panicking close skips the outer use and defer");
        HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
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
        auto* task = start(space, "deep", {"Int"}, "Int", &n, sizeof(n));
        HOST_REQUIRE(yk_space_pump(space, n, &steps) == YK_OK && steps == static_cast<uint32_t>(n));
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
        yk_gc_stats(space, &waiting);
        HOST_EXPECT(waiting.live_objects == before.live_objects + n + 1u, "one reachable frame per suspended depth");
        HOST_REQUIRE(outcome(space) == 0);
        auto prior = stats(space);
        if (cancelling)
            HOST_REQUIRE(yk_task_cancel(space, task) == YK_OK);
        HOST_REQUIRE(yk_task_step(space, task) == YK_OK);
        HOST_EXPECT(cancelling ? state(space, task) == YK_TASK_CANCELLED : intResult(space, task) == n, "terminal state after deep unwind");
        HOST_EXPECT(outcome(space) == n + 1 && stats(space).resumes - prior.resumes == static_cast<uint64_t>(n) + 1u, "unwind and clean the entire chain in one host turn");
        HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
        yk_gc_stats(space, &after);
        HOST_EXPECT(after.live_objects == before.live_objects, "resumed frames reclaimed");
    }

    n = stress ? 512 : 100000;
    auto* task = start(space, "many", {"Int"}, "Int", &n, sizeof(n));
    HOST_REQUIRE(yk_space_pump(space, n, &steps) == YK_OK && steps == static_cast<uint32_t>(n));
    HOST_EXPECT(intResult(space, task) == n, "bounded stack across repeated suspensions");
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
}

} // namespace

int runCoroutineExecutionTests() {
    int before = hosttest::failures();
    checkDeepValue();
    checkReentryPanic();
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
            checkFlow(space);
            checkCompletionPanic(space);
            HOST_EXPECT(!stats(space).active && !stats(space).tickets, "all tasks and tickets settled");
            HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
        }
    }
    return hosttest::failures() - before;
}
