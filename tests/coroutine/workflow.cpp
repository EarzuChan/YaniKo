#include "yaniko/bind.hpp"

#include <windows.h>

#include <array>
#include <concepts>
#include <cstdio>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>

namespace {

using Action = yk::SuspendFn<int32_t(int32_t)>;
using Consumer = yk::SuspendHandle<int32_t(uint64_t)>;

template <typename T>
concept MayYield = requires(T& call) { call.yield(); };
template <typename T>
concept MayAwaitLong = requires(T& call, const yk::AsyncToken<int64_t>& token) { call.await(token); };
template <typename T>
concept MayPost = requires { typename yk::AsyncToken<int32_t, T>; };
template <typename T>
concept MayConvert = requires { typename yk::AsyncToken<T, int32_t>; };
template <typename Sig>
concept MayBind = requires(yk::SpaceRef space) { space.bind_suspend<Sig>("probe", [](auto&, auto...) { return YK_ERR_DENIED; }); };

static_assert(std::movable<yk::Task<int32_t>> && !std::copyable<yk::Task<int32_t>>);
static_assert(std::movable<Consumer> && !std::copyable<Consumer> && !std::invocable<Consumer, uint64_t>);
static_assert(!std::invocable<yk::Rooted<Action>, int32_t> && std::invocable<yk::Rooted<yk::Fn<int32_t(int32_t)>>, int32_t>);
static_assert(!std::is_convertible_v<yk::Fn<int32_t(int32_t)>, Action> && !std::is_convertible_v<Action, yk::Fn<int32_t(int32_t)>>);
static_assert(yk::detail::supportedRootStorage<Action> && yk::detail::supportedRootStorage<YkString*> && yk::detail::supportedRootStorage<const YkString*>);
static_assert(!yk::detail::supportedRootStorage<std::string_view> && !yk::detail::supportedRootStorage<const char*> && !yk::detail::supportedRootStorage<std::string>);
static_assert(!yk::detail::supportedRootStorage<std::optional<std::string_view>> && !yk::detail::supportedRootStorage<std::optional<std::string>>);
static_assert(std::copyable<yk::AsyncToken<int64_t>> && !std::movable<yk::SuspendCall<int64_t>>);
static_assert(MayYield<yk::SuspendCall<void>> && !MayYield<yk::SuspendCall<int64_t>>);
static_assert(MayAwaitLong<yk::SuspendCall<int64_t>> && !MayAwaitLong<yk::SuspendCall<int32_t>>);
static_assert(MayPost<void> && MayPost<std::optional<std::string>> && MayPost<std::array<int32_t, 4>>);
static_assert(!MayPost<std::string_view> && !MayPost<std::optional<std::string_view>> && !MayPost<std::span<int32_t>>);
static_assert(!MayPost<yk::Space> && !MayPost<yk::SpaceRef> && !MayPost<yk::Task<int32_t>> && !MayPost<Consumer>);
static_assert(!MayPost<Action> && !MayPost<yk::Rooted<Action>> && !MayPost<std::optional<YkString*>> && !MayPost<std::array<Action, 2>>);

struct alignas(64) Point {
    int32_t x;
    int32_t y;
};
using PointType = yk::Struct<"coro_ui.HostPoint", Point, yk::Member<"x", &Point::x>, yk::Member<"y", &Point::y>>;

// 裸 YkString* 表示 String?，这里的可空层在数组外，元素必须是非空 String
struct LabelSlot {
    static constexpr const char* yk_type_name = YK_SIG_STRING;
    YkString* text;
};
static_assert(sizeof(LabelSlot) == sizeof(YkString*));

struct NullableLabelSlot {
    static constexpr const char* yk_type_name = YK_SIG_NULLABLE(YK_SIG_STRING);
    YkString* ptr;
};

// 独立实参可以自动转换，嵌在原样拷贝的值中则必须已经满足物理布局
using TextViews = std::array<std::string_view, 1>;
using RefSlots = std::array<yk::Ref<LabelSlot>, 1>;
static_assert(MayBind<std::string_view(yk::Ref<LabelSlot>)> && MayBind<yk::ArrayRef<std::string_view>()>);
static_assert(MayBind<std::array<Action, 2>(std::array<YkString*, 1>)> && MayBind<yk::ValueNullable<std::array<LabelSlot, 1>>()>);
static_assert(!MayBind<TextViews()> && !MayBind<void(TextViews)> && !MayConvert<TextViews>);
static_assert(!MayBind<RefSlots()> && !MayBind<yk::ValueNullable<RefSlots>()> && !MayConvert<RefSlots>);
static_assert(!MayBind<yk::ValueNullable<yk::Ref<LabelSlot>>()> && !MayBind<yk::ValueNullable<Action>()> && !MayBind<yk::ValueNullable<YkString*>()>);
static_assert(!MayBind<std::array<const char*, 1>()> && !MayConvert<std::array<std::optional<std::string_view>, 2>>);

struct Caption {
    static constexpr const char* yk_type_name = "coro_ui.Caption";
    YkString* text;
    int32_t n;
};

void check(bool ok, const char* expression, int line, yk::SpaceRef space) {
    if (!ok)
        throw std::runtime_error("line " + std::to_string(line) + " " + expression + " failed (" + std::string(space.last_error()) + ")");
}

#define CHECK(...) check((__VA_ARGS__), #__VA_ARGS__, __LINE__, space)

struct Record {
    DWORD convertedBy = 0;
    DWORD releasedBy = 0;
    int releases = 0;
};

struct Download {
    Record& record;
    int64_t value;

    ~Download() {
        record.releasedBy = GetCurrentThreadId();
        ++record.releases;
    }
};

struct Registration {
    Record& record;

    ~Registration() {
        record.releasedBy = GetCurrentThreadId();
        ++record.releases;
    }
};

void checkValues(yk::SpaceRef space) {
    CHECK(yk::HostTypeTrait<Action>::sig() == "SuspendFn(Int)->Int");
    CHECK(yk::HostTypeTrait<yk::NullableSuspendReceiverFn<int32_t(std::string)>>::sig() == "(SuspendReceiverFn(String)->Int)?");

    yk::Task<int32_t> wrong;
    CHECK(yk::SpaceRef{}.try_start("coro_ui", "readPair", wrong, "first", NullableLabelSlot{}) == YK_ERR_INVALID_ARG && !wrong);
    CHECK(space.try_start("coro_ui", "shown", wrong) != YK_OK && !wrong);
    CHECK(space.try_start("coro_ui", "instant", wrong, int64_t{1}) != YK_OK && !wrong);
    int32_t unchanged = 97;
    CHECK(space.try_call("coro_ui", "instant", &unchanged, 1) != YK_OK && unchanged == 97);
    CHECK(space.try_call("coro_ui", "shown", &unchanged) == YK_OK);

    // 参数帧在整数与字符串之间传入高对齐的宿主纯值，取出结果后以同一类型契约建值根
    auto aggregate = space.start<Point>("coro_ui", "movePoint", 10, Point{1, 3}, "label");
    CHECK(space.pump(2) == 1 && aggregate.state() == YK_TASK_DONE);
    CHECK(space.collect_gc() == YK_OK);
    auto point = space.value_root(aggregate.result());
    CHECK(aggregate.release() == YK_OK && space.collect_gc() == YK_OK);
    CHECK(point->x == 11 && point->y == 8);

    // 后一个实参转换成脚本字符串时可能收集，先保护前一个实参里的借用引用
    const bool stress = space.gc_stress();
    CHECK(space.set_gc_stress(true) == YK_OK);
    std::array<YkString*, 1> labels{yk_string_from_cstr(space.raw(), "first")};
    auto measured = space.start<int32_t>("coro_ui", "readLabels", labels, "end");
    CHECK(space.collect_gc() == YK_OK && measured.step() == YK_OK && measured.result() == 53);
    auto firstText = space.start<int32_t>("coro_ui", "readPair", LabelSlot{yk_string_from_cstr(space.raw(), "first")}, std::optional<std::string>{"end"});
    CHECK(space.collect_gc() == YK_OK && firstText.step() == YK_OK && firstText.result() == 53);
    auto secondText = space.resolve_suspend<int32_t(std::string_view, NullableLabelSlot)>("coro_ui", "readPair");
    auto secondValue = secondText.start("first", NullableLabelSlot{yk_string_from_cstr(space.raw(), "next")});
    CHECK(space.collect_gc() == YK_OK && secondValue.step() == YK_OK && secondValue.result() == 54);
    auto absent = secondText.start("first", NullableLabelSlot{});
    CHECK(absent.step() == YK_OK && absent.result() == 50);
    auto slot = space.start<int32_t>("coro_ui", "readLabels", std::array<NullableLabelSlot, 1>{{{yk_string_from_cstr(space.raw(), "item")}}}, "end");
    CHECK(space.collect_gc() == YK_OK && slot.step() == YK_OK && slot.result() == 43);

    // 静态签名可以接收脚本构造的含引用值，也可将它嵌入可空值和内联数组
    auto caption = space.start<int32_t>("coro_ui", "readCaption", space.call<Caption>("coro_ui", "makeCaption", 2), "x");
    CHECK(space.collect_gc() == YK_OK && caption.step() == YK_OK && caption.result() == 53);
    std::array<yk::ValueNullable<Caption>, 2> captions{{{space.call<Caption>("coro_ui", "makeCaption", 4), 1}, {}}};
    auto list = space.start<int32_t>("coro_ui", "readCaptionList", captions, "abc");
    CHECK(space.collect_gc() == YK_OK && list.step() == YK_OK && list.result() == 57);
    CHECK(space.set_gc_stress(stress) == YK_OK);

    auto missing = space.start<std::optional<std::string>>("coro_ui", "missing");
    CHECK(missing.step() == YK_OK && !missing.result());

    // 挂起结果中的函数值可以独立保活，也可作为强类型实参再次进入另一模块
    auto factory = space.start<yk::Rooted<Action>>("coro_ui", "callbackValue");
    CHECK(factory.step() == YK_OK);
    auto action = factory.result();
    CHECK(factory.release() == YK_OK && space.collect_gc() == YK_OK);
    auto first = action.start(int16_t{4});
    auto second = space.start(action.get(), 5);
    auto third = space.start<int32_t>("coro_io", "runAction", action, 6);
    CHECK(action.release() == YK_OK && space.collect_gc() == YK_OK);
    CHECK(space.pump(3) == 3 && first.result() == 5 && second.result() == 6 && third.result() == 7);

    auto captured = space.call<yk::Rooted<Action>>("coro_io", "makeAction", 8);
    auto forwarded = captured.start(2);
    CHECK(captured.release() == YK_OK && space.collect_gc() == YK_OK);
    CHECK(forwarded.step() == YK_OK && forwarded.result() == 11);

    // 析构分离与取消互不隐含。错误线程上的显式释放失败后，句柄仍交回原线程
    {
        auto unit = space.start("coro_ui", "unitValue");
        YkStatus denied = YK_OK;
        YkStatus textStatus = YK_OK;
        const std::string previousError(space.last_error());
        bool stateDenied = false;
        bool typeDenied = false;
        bool hiddenError = false;
        std::thread wrongThread([&] {
            denied = unit.release();
            textStatus = space.try_start("coro_ui", "readPair", wrong, "first", std::optional<std::string>{"end"});
            hiddenError = space.last_error() == "YaniKo host operation denied";
            // 动态结构体签名依赖当前空间的类型映射，查询失败可能早于进入 C 任务接口
            try {
                (void)space.start<Point>("coro_ui", "movePoint", 10, Point{1, 3}, "label");
            } catch (const yk::HostError& error) {
                typeDenied = error.status() == YK_ERR_DENIED && std::string(error.what()) == "YaniKo host operation denied";
            }
            try {
                (void)unit.state();
            } catch (const yk::HostError& error) {
                stateDenied = error.status() == YK_ERR_DENIED && std::string(error.what()) == "YaniKo host operation denied";
            }
        });
        wrongThread.join();
        CHECK(stateDenied && typeDenied && hiddenError && space.last_error() == previousError);
        CHECK(denied == YK_ERR_DENIED && unit && unit.state() == YK_TASK_READY);
        CHECK(textStatus == YK_ERR_DENIED && !wrong);
    }
    CHECK(space.task_stats().active == 1 && space.pump(1) == 1 && space.task_stats().active == 0);

    auto abandoned = space.async<void>();
    CHECK(abandoned.post() == YK_OK && space.abandon(abandoned) == YK_OK && abandoned.post() == YK_ERR_DENIED);
    CHECK(space.task_stats().tickets == 0);
}

enum class Pause {
    Yield,
    Delay,
    Fail
};

void checkNative(yk::SpaceRef space, Pause& pause) {
    auto immediate = space.start<int64_t>("coro_ui", "waitOnly", uint64_t{0});
    CHECK(immediate.state() == YK_TASK_DONE && immediate.result() == 99);

    pause = Pause::Delay;
    uint64_t now = 31;
    CHECK(space.set_clock([](void* data) noexcept { return *static_cast<uint64_t*>(data); }, &now) == YK_OK);
    auto timer = space.start("coro_ui", "unitValue");
    CHECK(timer.state() == YK_TASK_WAITING && space.next_timeout() == 10);
    now += 9;
    CHECK(space.pump(1) == 0 && space.next_timeout() == 1);
    ++now;
    CHECK(space.pump(1) == 1 && timer.state() == YK_TASK_DONE);
    timer.result();
    CHECK(space.set_clock(nullptr) == YK_OK);

    // 捕获回调中的异常不可穿越 C 边界。首次调用失败时仍接收并释放终态句柄
    pause = Pause::Fail;
    yk::Task<void> failed;
    CHECK(space.try_start("coro_ui", "unitValue", failed) == YK_ERR_PANIC && failed && failed.state() == YK_TASK_PANICKED);
    CHECK(failed.try_result(nullptr) == YK_ERR_PANIC && failed.release() == YK_OK);
    try {
        (void)space.start("coro_ui", "unitValue");
        CHECK(false);
    } catch (const yk::HostError& error) {
        CHECK(error.status() == YK_ERR_PANIC);
    }
    pause = Pause::Yield;
}

// SDK 已写入返回槽、转换回调尚未离开时，由临时对象的析构触发收集
struct ConvertedText {
    std::string text;
    YkSpace* space;
    YkStatus& collected;

    operator std::string() && {
        return std::move(text);
    }

    ~ConvertedText() {
        collected = yk_gc_collect(space);
    }
};

void checkConversions(yk::SpaceRef space, bool vm) {
    using TextBox = yk::Ref<yk::Class<"coro_host.Box<String>">>;
    yk::Rooted<void*> valid;
    YkStatus collected = YK_ERR_DENIED;
    auto text = space.async<std::string>([&collected, prior = space.start<int32_t>("coro_ui", "instant", 7)](YkSpace* owner, std::string& result) {
        if (prior.result() != 7)
            throw std::runtime_error("lost a previous task result");
        return ConvertedText{std::move(result), owner, collected};
    });
    auto fail = space.async<std::string, int32_t>([](int32_t) -> std::string { throw std::runtime_error("test converter failed"); });
    auto box = space.async<TextBox, void>([&valid](YkSpace* owner) { return TextBox(valid.raw(), owner); });
    CHECK(space.bind_suspend<void(uint64_t)>("host.timer", [](auto& call, uint64_t) { return call.yield(); }) == YK_OK);
    CHECK(space.bind_suspend<std::string(uint64_t)>("host.text", [text, fail](auto& call, uint64_t id) {
        if (!id) {
            auto st = call.complete("ready");
            return st == YK_OK ? yk_gc_collect(call.space()) : st;
        }
        if (id == fail.id())
            return call.await(fail);
        return id == text.id() ? call.await(text) : YK_ERR_INVALID_ARG;
    }) == YK_OK);
    CHECK(space.bind_suspend<TextBox(uint64_t)>("host.box", [box](auto& call, uint64_t id) { return id == box.id() ? call.await(box) : YK_ERR_INVALID_ARG; }) == YK_OK);
    using Actions = yk::ArrayRef<Action>;
    CHECK(space.bind_suspend<Actions(uint64_t)>("host.actions", [](auto& call, uint64_t id) {
        auto* raw = yk::SpaceRef(call.space()).call<void*>("coro_host", id ? "invalidActions" : "validActions");
        auto st = call.complete(Actions(static_cast<YkArray*>(raw)));
        return !id && st == YK_OK ? yk_gc_collect(call.space()) : st;
    }) == YK_OK);
    const char* idType = "ULong";
    const YkHostFuncSig stop{0u, 1u, &idType, "Nothing"};
    CHECK(yk_space_bind_suspend(space.raw(), "host.stop", [](YkSpace*, void*, YkSuspendCall*, void*, void*) { return YK_ERR_DENIED; }, nullptr, nullptr, &stop) == YK_OK);
    using Labels = yk::ValueNullable<std::array<LabelSlot, 1>>;
    CHECK(space.bind_suspend<Labels(uint64_t)>("host.labels", [](auto& call, uint64_t id) {
        Labels labels{{LabelSlot{yk_string_from_cstr(call.space(), "held")}}, static_cast<uint8_t>(id != 0)};
        auto status = call.complete(labels);
        return status == YK_OK ? yk_gc_collect(call.space()) : status;
    }) == YK_OK);
    using MaybeUnit = yk::ValueNullable<void>;
    static_assert(sizeof(MaybeUnit) == 1);
    auto maybe = space.async<MaybeUnit>();
    CHECK(space.bind_suspend<MaybeUnit(uint64_t)>("host.maybe", [maybe](auto& call, uint64_t id) { return id == 0 ? call.complete(MaybeUnit{}) : call.await(maybe); }) == YK_OK);
    CHECK(space.bind("host.echo", [](Action value) { return value; }) == YK_OK);
    CHECK(space.load_module_file(vm ? YK_CORO_DIR "/coro_host.ykb" : YK_CORO_DIR "/coro_host.ykn") == YK_OK);
    CHECK(space.start<int32_t>("coro_host", "labelCount", uint64_t{0}).result() == 0);
    auto labels = space.start<int32_t>("coro_host", "labelCount", uint64_t{1});
    CHECK(yk_gc_collect(space.raw()) == YK_OK && labels.step() == YK_OK && labels.result() == 4);
    CHECK(!space.start<MaybeUnit>("coro_host", "maybe", uint64_t{0}).result().has);
    auto pending = space.start<MaybeUnit>("coro_host", "maybe", maybe.id());
    CHECK(maybe.post(MaybeUnit{1}) == YK_OK && pending.step() == YK_OK && pending.result().has == 1);
    auto passed = space.start<MaybeUnit>("coro_host", "passMaybe", pending.result());
    CHECK(passed.step() == YK_OK && passed.result().has == 1);
    CHECK(space.start<int32_t>("coro_host", "measureNow", pending.result(), "end").result() == 9);
    CHECK(space.start<int32_t>("coro_host", "callFirst", uint64_t{0}).result() == 42);
    yk::Task<int32_t> wrong;
    CHECK(space.try_start("coro_host", "callFirst", wrong, uint64_t{1}) == YK_ERR_PANIC && wrong.state() == YK_TASK_PANICKED);

    // 先到的独立字符串只在原线程转换为脚本对象。裸引用由空间侧显式根持有
    CHECK(text.post("early") == YK_OK);
    auto reader = space.call<yk::Rooted<yk::SuspendFn<std::string(uint64_t)>>>("coro_host", "reader");
    auto read = reader.start(text.id());
    CHECK(read.step() == YK_OK && collected == YK_OK && space.collect_gc() == YK_OK && read.result() == "early");
    valid = space.call<yk::Rooted<void*>>("coro_host", "valid");
    auto unpack = space.start<std::string>("coro_host", "unpack", box.id());
    CHECK(box.post() == YK_OK && space.collect_gc() == YK_OK && unpack.step() == YK_OK && unpack.result() == "good");
    auto failed = space.start<std::string>("coro_host", "text", fail.id());
    CHECK(fail.post(0) == YK_OK && failed.step() == YK_ERR_PANIC && failed.state() == YK_TASK_PANICKED && space.task_stats().tickets == 0);

    auto receiver = space.start<yk::SuspendReceiverFn<int32_t(std::string, int32_t)>>("coro_host", "receiver");
    auto method = space.start(receiver.result(), "test", 40);
    CHECK(receiver.release() == YK_OK && space.collect_gc() == YK_OK && method.step() == YK_OK && method.result() == 44);
    auto deferred = space.call<yk::Rooted<Action>>("coro_host", "deferred");
    auto applied = space.start<int32_t>("coro_host", "apply", deferred, 40);
    CHECK(applied.step() == YK_OK && applied.result() == 41);
}

void run(bool uiVm, bool ioVm, bool cancel, bool structured) {
    std::fprintf(stderr, "[coroutine-cpp] UI %s -> fetch %s, %s\n", uiVm ? "VM" : "AOT", ioVm ? "VM" : "AOT", cancel ? "cancel" : "resume");
    const DWORD owner = GetCurrentThreadId();
    Record payload, registration;
    Pause pause = Pause::Yield;
    yk::AsyncToken<int64_t, Download> token;
    int panics = 0;
    yk::Space space;
    CHECK(space.set_panic_hook([](YkSpace*, const char*, const YkStackFrameInfo*, uint32_t, void* data) noexcept { ++*static_cast<int*>(data); }, &panics) == YK_OK);
    CHECK(space.bind_type<PointType>() == YK_OK);
    CHECK(space.bind_suspend<void()>("steps.pause", [&](yk::SuspendCall<void>& call) {
        if (pause == Pause::Fail)
            throw std::runtime_error("test callback failed");
        return pause == Pause::Delay ? call.delay(10) : call.yield();
    }) == YK_OK);
    CHECK(space.bind_suspend<int64_t(uint64_t)>("steps.wait", [&](yk::SuspendCall<int64_t>& call, uint64_t id) {
        if (!id)
            return call.complete(99);
        return id == token.id() ? call.await(token) : YK_ERR_INVALID_ARG;
    }) == YK_OK);
    CHECK(space.load_module_file(ioVm ? YK_STD_YKB_PATH : YK_STD_YKN_PATH) == YK_OK);
    CHECK(space.load_module_file(ioVm ? YK_CORO_DIR "/coro_io.ykb" : YK_CORO_DIR "/coro_io.ykn") == YK_OK);
    CHECK(space.load_module_file(uiVm ? YK_CORO_DIR "/coro_ui.ykb" : YK_CORO_DIR "/coro_ui.ykn") == YK_OK);

    CHECK(space.start<int32_t>("coro_ui", "instant", 0).result() == 0);
    CHECK(space.task_stats().frames_allocated == 0);
    CHECK(space.unbind_call<int32_t(int32_t)>("coro_ui", "instant") == YK_OK);
    token = space.async<int64_t, Download>([lease = std::make_unique<Registration>(registration)](const Download& item) {
        lease->record.convertedBy = GetCurrentThreadId();
        return item.value;
    });
    auto launch = space.resolve_suspend<int32_t(uint64_t)>("coro_ui", structured ? "displayStructured" : "displayResult");
    auto task = launch.start(token.id());
    CHECK(launch.release() == YK_OK && task.state() == YK_TASK_WAITING);
    const bool automatic = structured && !cancel;
    CHECK(task.step() == YK_ERR_NOT_FOUND);
    if (structured) {
        CHECK(space.task_stats().active == 4 && space.call<int32_t>("coro_io", "events") == 0);
        if (!automatic)
            CHECK(space.collect_gc() == YK_OK && space.pump(16) == 4);
    } else {
        CHECK(space.task_stats().frames_allocated == 2);
    }
    CHECK(space.call<int32_t>("coro_io", "events") == (automatic ? 0 : 12) && space.call<int32_t>("coro_ui", "shown") == -1);
    CHECK(space.collect_gc() == YK_OK);

    // 工作线程只拿到生产端引用和独立数据，投递本身不执行脚本
    HANDLE event = space.completion_event();
    CHECK(WaitForSingleObject(event, 0) == WAIT_TIMEOUT);
    YkStatus posted = YK_ERR_DENIED;
    auto data = std::make_unique<Download>(payload, 42);
    std::thread worker([token, &data, &posted] { posted = token.post(data); });
    // 正常的结构化下载从子任务排队起完全交给默认循环，取消路径则在宿主接收投递后接管
    auto driven = automatic ? task.run() : YK_OK;
    worker.join();
    CHECK(posted == YK_OK && !data && driven == YK_OK);
    if (!automatic) {
        CHECK(WaitForSingleObject(event, 0) == WAIT_OBJECT_0);
        CHECK(!payload.releases && !registration.releases && !registration.convertedBy);
        CHECK(task.state() == YK_TASK_WAITING && space.call<int32_t>("coro_io", "events") == 12);
        CHECK(space.pump(0) == 0 && task.state() == (structured ? YK_TASK_WAITING : YK_TASK_READY));
        if (cancel)
            CHECK(task.cancel() == YK_OK && task.state() == YK_TASK_CANCEL_PENDING);
        CHECK(space.collect_gc() == YK_OK);
        CHECK(structured ? task.run() == YK_OK : space.pump(1) == 1);
    }
    CHECK(WaitForSingleObject(event, 0) == WAIT_TIMEOUT);
    Record rejected;
    auto duplicate = std::make_unique<Download>(rejected, 0);
    CHECK(token.post(duplicate) == YK_ERR_DENIED && duplicate && rejected.releases == 0);
    CHECK(task.state() == (cancel ? YK_TASK_CANCELLED : YK_TASK_DONE));
    CHECK(registration.convertedBy == (cancel ? 0 : owner) && registration.releasedBy == owner && registration.releases == 1);
    CHECK(payload.releasedBy == owner && payload.releases == 1);
    CHECK(space.call<int32_t>("coro_io", "events") == (cancel ? 124568 : 12345678));
    CHECK(space.call<int32_t>("coro_ui", "shown") == (cancel ? -1 : 42));
    int32_t value = -9;
    CHECK(task.try_result(&value) == (cancel ? YK_ERR_DENIED : YK_OK) && value == (cancel ? -9 : 42));
    CHECK(task.release() == YK_OK);

    if (!cancel && !structured) {
        checkValues(space);
        checkNative(space, pause);
        checkConversions(space, uiVm);
    }
    auto stats = space.task_stats();
    CHECK(!stats.active && !stats.tickets && panics == (cancel || structured ? 0 : 4));
    // 原生绑定可持有另一个任务，其析构发生在所有脚本取消并且 VM/AOT 模块退出之后
    CHECK(space.bind_suspend<int32_t()>("hold.task", [prior = space.start<int32_t>("coro_ui", "instant", 71)](auto& call) { return call.complete(prior.result()); }) == YK_OK);
    CHECK(space.destroy() == YK_OK);
    CHECK(token.post(duplicate) == YK_ERR_DENIED && duplicate);
}

} // namespace

int main() {
    try {
#ifndef YK_CORO_PURE_AOT
        yk_vm_install();
#endif
        for (bool cancel : {false, true}) {
            for (bool structured : {false, true}) {
#ifdef YK_CORO_PURE_AOT
                run(false, false, cancel, structured);
#else
                run(true, true, cancel, structured);
                run(true, false, cancel, structured);
                run(false, true, cancel, structured);
                run(false, false, cancel, structured);
#endif
            }
        }
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "[coroutine-cpp] %s\n", error.what());
        return 1;
    }
}
