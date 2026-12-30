#include "host_groups.h"
#include "coroutine_support.hpp"
#include "dev_test_hooks.hpp"
#include "yaniko/dev.h"
#include "core/dev_bridge.h"
#include "core/space_internal.h"

namespace {

using namespace hosttest;
using namespace hosttest::coroutine;
using Bytes = std::vector<uint8_t>;

const std::string provider = R"(namespace effects
internal var count = 0
public fun mark() { count += 1 }
public fun read(): Int = count
public fun value(): Int = 5
public class Foreign
public fun action(n: Int): () -> Int = { n + value() }
public const val OFFSET: Int = 4
public inline fun plus(n: Int): Int = n + 1
public inline fun inside(f: () -> Unit) { f() }
public fun <T> echo(v: T): T = v
public fun defaulted(n: Int = 5): Int = n
)";

const std::string screen = R"(namespace screen
import effects.*

@Native("steps.pause") internal suspend fun pauseNow()
@Native("steps.wait") internal suspend fun waitValue(ticket: ULong): Long
@Native("steps.timer") internal suspend fun rest()

internal const val FOLDED: Int = 1 + OFFSET
internal fun helper(): Int = value()
public suspend fun futureInline(): Int {
    pauseNow()
    return plus(4)
}
public suspend fun insideInline(): Int {
    inside { pauseNow() }
    return 5
}
public suspend fun futureConst(): Int {
    pauseNow()
    return FOLDED
}
public suspend fun futureGeneric(): Int {
    pauseNow()
    return echo(5)
}
public suspend fun futureDefault(): Int {
    pauseNow()
    return defaulted()
}
public suspend fun pastEmbedded(): Int {
    val x = plus(echo(FOLDED)) + defaulted()
    pauseNow()
    return x
}
public suspend fun resumePath(): Int {
    pauseNow()
    return helper()
}
public suspend fun pending(id: ULong): Int {
    val n = waitValue(id)
    return n.toInt() + helper()
}
public suspend fun timed(): Int {
    rest()
    return helper()
}
public suspend fun cleanupPath() {
    defer { mark() }
    pauseNow()
}
internal class Snapshot(internal val n: Int)
public suspend fun stored(): Int {
    val value = Snapshot(helper())
    pauseNow()
    return value.n
}
public suspend fun past(): Int {
    val n = helper()
    pauseNow()
    return n
}
public suspend fun stages(): Int {
    pauseNow()
    val n = helper()
    pauseNow()
    return n
}
internal class Link(internal val run: () -> Int) {
    internal var next: Link? = null
}
public suspend fun captured(): Int {
    val link = Link(action(12))
    link.next = link
    pauseNow()
    return link.next!!.run()
}
internal suspend fun <T : AnyRef> matches(x: AnyRef): Int {
    pauseNow()
    return if (x is T) 1 else 2
}
public suspend fun hidden(): Int = matches<Foreign>("x")
internal class ScreenBox<T : AnyRef>(internal val item: T)
public suspend fun nestedWitness(): Int {
    pauseNow()
    val result = matches<ScreenBox<Foreign>>("x")
    pauseNow()
    return result
}
)";

std::string editedProvider() {
    std::string source = provider;
    source.replace(source.find("= 5"), 3, "= 9");
    return source;
}

void requireStatus(YkSpace* space, YkStatus actual, YkStatus wanted, const char* label) {
    if (actual != wanted)
        std::cerr << "[coroutine] " << label << " expected " << wanted << " got " << actual << ": " << lastError(space) << "\n";
    HOST_REQUIRE(actual == wanted);
}

void replace(YkSpace* space, const Bytes& patch, YkStatus wanted, const char* label) {
    auto gen = ykrt_space_hot_swap_generation(space);
    requireStatus(space, yk_space_hot_replace_module(space, patch.data(), patch.size()), wanted, label);
    HOST_REQUIRE(ykrt_space_hot_swap_generation(space) == gen + (wanted == YK_OK));
    if (wanted == YK_ERR_DENIED)
        HOST_EXPECT(lastError(space).find("suspended") != std::string::npos, std::string(label) + " checked at the final safe point");
}

// 挂起身份、可空层次与共享泛型实参都属于连接契约。先独立核对 M6，再交叉冷装载
void checkLinkContracts() {
    auto check = [](const std::string& before, const std::string& after, const std::string& body, const std::string& declarations = "") {
        const std::string prefix = "namespace ops\npublic class Holder<T>(internal val value: T)\n";
        const std::string consumer = "import ops.*\n" + declarations + "public suspend fun run(): Int {\n    " + body + "\n}\n";
        auto expected = compileVm("ops", prefix + before);
        auto different = compileVm("ops", prefix + after);
        auto image = compileVmWithDep("consumer", consumer, "ops", prefix + before);
        for (bool match : {false, true}) {
            auto* space = newVmSpace();
            const auto& providerImage = match ? expected : different;
            HOST_REQUIRE(yk_space_load_module(space, providerImage.data(), providerImage.size(), nullptr, 0) == YK_OK);
            if (match)
                replace(space, different, YK_ERR_BAD_MODULE, before.c_str());
            auto status = yk_space_load_module(space, image.data(), image.size(), nullptr, 0);
            requireStatus(space, status, match ? YK_OK : YK_ERR_BAD_BYTECODE, body.c_str());
            if (match) {
                auto* task = start(space, "run", {}, "Int", nullptr, 0, "consumer");
                HOST_REQUIRE(intResult(space, task) == 33);
                HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
            }
            HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
        }
    };
    check("public suspend fun batch(vararg xs: Int): Int = xs.size + 30\n", "public suspend fun batch(xs: List<Int>): Int = 44\n", "return batch(1, 2, 3)");
    check("public interface Batch { internal suspend operator fun invoke(vararg xs: Int): Int }\n", "public interface Batch { internal suspend operator fun invoke(xs: List<Int>): Int }\n", "val b: Batch = Count()\n    return b(1, 2, 3)",
          "internal class Count : Batch { public override suspend fun invoke(vararg xs: Int): Int = xs.size + 30 }\n");
    check("public fun maybe(g: (() -> Int)?): Int = 33\n", "public fun maybe(g: () -> Int?): Int = 44\n", "return maybe(null)");
    check("public fun take(g: Holder<() -> Int?>?): Int = 33\n", "public fun take(g: Holder<(() -> Int)?>?): Int = 44\n", "return take(null)");
    check("public fun take(g: Holder<String.() -> Int>?): Int = 33\n", "public fun take(g: Holder<(String) -> Int>?): Int = 44\n", "return take(null)");
    check("public suspend fun maybe(g: (() -> Int)?): Int = 33\n", "public suspend fun maybe(g: () -> Int?): Int = 44\n", "return maybe(null)");
    check("public fun maybe(f: suspend () -> Int, g: (() -> Int)?): Int = 33\n", "public fun maybe(f: suspend () -> Int, g: () -> Int?): Int = 44\n", "return maybe({ 7 }, null)");
    check("public fun take(g: Holder<suspend () -> Int>?): Int = 33\n", "public fun take(g: Holder<() -> Int>?): Int = 44\n", "return take(null)");
    check("public suspend fun take(g: Holder<() -> Int?>?): Int = 33\n", "public suspend fun take(g: Holder<(() -> Int)?>?): Int = 44\n", "return take(null)");
    check("public fun read(): Array<suspend () -> Int>? = null\n", "public fun read(): Array<() -> Int>? = null\n", "return if (read() == null) 33 else 0");
    check("public var slot: Holder<suspend () -> Int>? = null\n", "public var slot: Holder<() -> Int>? = null\n", "return if (slot == null) 33 else 0");
    check("public var slot: Holder<suspend () -> Int>? = null\n", "public var slot: Holder<() -> Int>? = null\n", "slot = null\n    return 33");
}

// 默认实现、显式重写和本地委托只在省略实参时依赖原始接口声明
void checkInterfaceDefaults() {
    const std::string ops = R"(namespace ops
public interface Step {
    internal suspend operator fun invoke(n: Int = 33, vararg xs: Int): Int = n + xs.size
}
)";
    const std::string caller = R"(import ops.*
internal class Direct : Step
internal interface Child : Step { internal override suspend fun invoke(value: Int, vararg xs: Int): Int }
internal class Explicit : Child { internal override suspend fun invoke(amount: Int, vararg xs: Int): Int = amount + xs.size }
internal fun child(): Child = Explicit()
internal class Wrapped(step: Step) : Step by step
public suspend fun run(): Int = )";
    const auto current = compileVm("ops", ops);
    auto changed = ops;
    changed.replace(changed.find("33"), 2, "44");
    const auto different = compileVm("ops", changed);
    const std::pair<const char*, bool> calls[] = {{"Direct()()", true}, {"Wrapped(Direct())()", true}, {"Wrapped(Direct())(33)", false}, {"Explicit()()", true}, {"child()()", true}, {"child()(33)", false}};
    for (const auto& [expr, usesDefault] : calls) {
        auto consumer = compileVmWithDep("consumer", caller + expr + "\n", "ops", ops);
        for (bool match : {false, true}) {
            auto* space = newVmSpace();
            const auto& image = match ? current : different;
            HOST_REQUIRE(yk_space_load_module(space, image.data(), image.size(), nullptr, 0) == YK_OK);
            const auto status = yk_space_load_module(space, consumer.data(), consumer.size(), nullptr, 0);
            if (usesDefault && !match) {
                requireStatus(space, status, YK_ERR_BAD_BYTECODE, expr);
                HOST_REQUIRE(lastError(space).find("default:type:ops.Step.invoke") != std::string::npos);
            } else {
                requireStatus(space, status, YK_OK, expr);
                if (match)
                    replace(space, different, usesDefault ? YK_ERR_BAD_MODULE : YK_OK, expr);
                auto* task = start(space, "run", {}, "Int", nullptr, 0, "consumer");
                HOST_REQUIRE(intResult(space, task) == 33 && yk_task_release(space, task) == YK_OK);
            }
            HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
        }
    }
}

void checkStaticContracts() {
    auto* space = newVmSpace();
    const YkHostFuncSig pauseSig{0u, 0u, nullptr, "Unit"};
    HOST_REQUIRE(bind_test_steps(space) == YK_OK);
    HOST_REQUIRE(yk_space_bind_suspend(space, "steps.other", test_pause, nullptr, nullptr, &pauseSig) == YK_OK);
    const std::string call = "public suspend fun invokeStep() { step() }\n";
    const std::string native = "@Native(\"steps.pause\") internal suspend fun step()\n";
    const std::string body = "internal suspend fun step() {}\n";
    HOST_REQUIRE(loadVm(space, "nativeStep", native + call) == YK_OK);
    HOST_REQUIRE(loadVm(space, "bodyStep", body + call) == YK_OK);
    replace(space, compileVm("nativeStep", body + call), YK_ERR_BAD_MODULE, "suspend native replaced with a script body");
    replace(space, compileVm("bodyStep", native + call), YK_ERR_BAD_MODULE, "suspend script body replaced with a native");
    replace(space, compileVm("nativeStep", "@Native(\"steps.other\") internal suspend fun step()\n" + call), YK_ERR_BAD_MODULE, "suspend native binding changed");
    replace(space, compileVm("nativeStep", "@Native(\"steps.other\") internal suspend fun extra()\n" + native + call), YK_OK, "suspend native binding moved in the table");
    const std::string plain = "public fun f(): Int = 1\n";
    const std::string suspend = "public suspend fun f(): Int = 1\n";
    HOST_REQUIRE(loadVm(space, "pure", plain) == YK_OK);
    HOST_REQUIRE(loadVm(space, "capable", suspend) == YK_OK);
    replace(space, compileVm("pure", suspend), YK_ERR_BAD_MODULE, "ordinary to suspend");
    replace(space, compileVm("capable", plain), YK_ERR_BAD_MODULE, "suspend to ordinary");
    const std::string nested = "public suspend fun f(g: () -> (suspend () -> Int)?): Int = 1\n";
    HOST_REQUIRE(loadVm(space, "nested", nested) == YK_OK);
    for (auto alternative : {"() -> suspend () -> Int?", "(() -> suspend () -> Int)?", "() -> (() -> Int)?"}) {
        auto source = std::string("public suspend fun f(g: ") + alternative + "): Int = 1\n";
        replace(space, compileVm("nested", source), YK_ERR_BAD_MODULE, "nested callback signature");
    }
    replace(space, compileVm("nested", nested), YK_OK, "unchanged nested signature");
    auto* task = start(space, "f", {}, "Int", nullptr, 0, "capable");
    HOST_REQUIRE(intResult(space, task) == 1 && stats(space).frames_allocated == 0u);
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);

    // 同一隐式绑定可以复用参数布局，每次执行仍查找当前实现，完整名与短名共享一次登记
    const YkHostFuncSig fSig{0, 0, nullptr, "Int"};
    int32_t value = 0;
    HOST_REQUIRE(yk_space_call(space, "capable", "capable.f", &fSig, nullptr, &value) == YK_ERR_DENIED);
    replace(space, compileVm("capable", "public suspend fun f(): Int = 17\n"), YK_OK, "updated body behind an implicit suspend binding");
    task = start(space, "capable.f", {}, "Int", nullptr, 0, "capable");
    HOST_REQUIRE(intResult(space, task) == 17 && yk_task_release(space, task) == YK_OK);
    HOST_REQUIRE(yk_space_unbind_call(space, "capable", "f", &fSig) == YK_OK);
    HOST_REQUIRE(yk_space_unbind_call(space, "capable", "capable.f", &fSig) == YK_ERR_NOT_FOUND);
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
}

// 已完成任务的复合结果与其他宿主值根一起迁移，不延长退役版本寿命
void checkResultLifetime() {
    const std::string source = R"(@Native("steps.pause") internal suspend fun pauseNow()
@Align(64)
public struct Response(public val text: String, public val code: Int)
public suspend fun request(n: Int): Response {
    pauseNow()
    return Response("old-" + n, n)
}
public suspend fun number(): Int = 7
)";
    auto* space = newVmSpace();
    HOST_REQUIRE(bind_test_steps(space) == YK_OK);
    HOST_REQUIRE(loadVm(space, "results", source) == YK_OK);
    auto modified = source;
    modified.replace(modified.find("old-"), 4, "new-");
    auto patch = compileVm("results", modified);
    int32_t n = 23;
    auto* task = start(space, "request", {"Int"}, "results.Response", &n, sizeof(n), "results");
    auto* scalar = start(space, "number", {}, "Int", nullptr, 0, "results");
    auto* aborted = start(space, "request", {"Int"}, "results.Response", &n, sizeof(n), "results");
    HOST_REQUIRE(yk_task_cancel(space, aborted) == YK_OK);
    HOST_REQUIRE(yk_task_step(space, aborted) == YK_OK);
    HOST_REQUIRE(state(space, aborted) == YK_TASK_CANCELLED);
    finish(space, task);
    replace(space, patch, YK_OK, "completed aggregate and cancelled handles");
    auto retired = [&]() {
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
        uint32_t activeAot = 0, retiredAot = 0, count = 0;
        ykrt_space_debug_version_stats(space, &activeAot, &retiredAot, &count);
        return count;
    };
    HOST_REQUIRE(retired() == 0u && retired() == 0u);
    struct alignas(64) Response {
        YkString* text;
        int32_t code;
    } result{};
    HOST_REQUIRE(yk_task_result(space, task, &result, sizeof(result)) == YK_OK);
    HOST_REQUIRE(result.code == n && result.text && std::string(yk_string_data(result.text)) == "old-23");
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
    HOST_REQUIRE(retired() == 0u);
    HOST_REQUIRE(intResult(space, scalar) == 7 && state(space, aborted) == YK_TASK_CANCELLED);
    HOST_REQUIRE(yk_task_release(space, scalar) == YK_OK && yk_task_release(space, aborted) == YK_OK);
    task = start(space, "request", {"Int"}, "results.Response", &n, sizeof(n), "results");
    finish(space, task);
    HOST_REQUIRE(yk_task_result(space, task, &result, sizeof(result)) == YK_OK);
    HOST_REQUIRE(result.text && std::string(yk_string_data(result.text)) == "new-23");
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
}

void bindScreen(YkSpace* space) {
    HOST_REQUIRE(bind_test_steps(space) == YK_OK);
    const YkHostFuncSig sig{0u, 0u, nullptr, "Unit"};
    auto delay = [](YkSpace*, void*, YkSuspendCall* call, void*, void*) { return yk_suspend_delay(call, UINT64_MAX); };
    HOST_REQUIRE(yk_space_bind_suspend(space, "steps.timer", delay, nullptr, nullptr, &sig) == YK_OK);
}

void checkReachability() {
    auto* space = newVmSpace();
    bindScreen(space);
    HOST_REQUIRE(loadVm(space, "effects", provider) == YK_OK);
    HOST_REQUIRE(loadVm(space, "other", "public fun read(): Int = 1\n") == YK_OK);
    auto old = compileVmWithDep("screen", screen, "effects", provider);
    auto patch = compileVm("effects", editedProvider());
    auto unrelated = compileVm("other", "public fun read(): Int = 3\n");
    requireStatus(space, yk_space_load_module(space, old.data(), old.size(), nullptr, 0), YK_OK, "load screen");

    auto* task = start(space, "resumePath", {}, "Int", nullptr, 0, "screen");
    replace(space, old, YK_ERR_DENIED, "frame owner");
    YkBytecodePatch both[] = {{unrelated.data(), unrelated.size()}, {patch.data(), patch.size()}};
    requireStatus(space, yk_space_hot_replace_modules(space, both, 2), YK_ERR_DENIED, "batch includes resume dependency");
    HOST_REQUIRE(ykrt_space_hot_swap_generation(space) == 0 && callInt(space, "other", "read") == 1);
    replace(space, unrelated, YK_OK, "unrelated edit");
    HOST_REQUIRE(callInt(space, "other", "read") == 3);
    finish(space, task);
    HOST_REQUIRE(intResult(space, task) == 5);

    task = start(space, "cleanupPath", {}, "Unit", nullptr, 0, "screen");
    replace(space, patch, YK_ERR_DENIED, "registered cleanup only");
    HOST_REQUIRE(yk_task_cancel(space, task) == YK_OK);
    replace(space, patch, YK_ERR_DENIED, "pending cleanup");
    cancel(space, task);
    HOST_REQUIRE(callInt(space, "effects", "read") == 1);

    auto* timed = start(space, "timed", {}, "Int", nullptr, 0, "screen");
    HOST_REQUIRE(state(space, timed) == YK_TASK_WAITING && yk_task_release(space, timed) == YK_OK);
    replace(space, patch, YK_ERR_DENIED, "detached task in timer heap");
    replace(space, unrelated, YK_OK, "unrelated to detached timer");
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);

    space = newVmSpace();
    bindScreen(space);
    HOST_REQUIRE(loadVm(space, "effects", provider) == YK_OK);
    HOST_REQUIRE(loadVm(space, "other", "public fun read(): Int = 1\n") == YK_OK);
    HOST_REQUIRE(yk_space_load_module(space, old.data(), old.size(), nullptr, 0) == YK_OK);
    YkAsyncToken* token = nullptr;
    HOST_REQUIRE(yk_async_create(space, nullptr, nullptr, &token) == YK_OK);
    uint64_t id = yk_async_id(token);
    int64_t value = 16;
    task = start(space, "pending", {"ULong"}, "Int", &id, sizeof(id), "screen");
    replace(space, patch, YK_ERR_DENIED, "awaiting independent result");
    HOST_REQUIRE(yk_async_post(token, &value, nullptr) == YK_OK);
    yk_async_release(token);
    replace(space, patch, YK_ERR_DENIED, "posted without polling");
    uint32_t steps;
    HOST_REQUIRE(yk_space_pump(space, 0, &steps) == YK_OK && state(space, task) == YK_TASK_READY);
    replace(space, patch, YK_ERR_DENIED, "accepted without conversion");
    replace(space, unrelated, YK_OK, "unrelated to accepted completion");
    finish(space, task);
    HOST_REQUIRE(intResult(space, task) == 21 && yk_task_release(space, task) == YK_OK);

    for (auto name : {"captured", "hidden"}) {
        task = start(space, name, {}, "Int", nullptr, 0, "screen");
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
        replace(space, patch, YK_ERR_DENIED, name);
        replace(space, unrelated, YK_OK, "unrelated to captured dependency");
        finish(space, task);
        HOST_REQUIRE(intResult(space, task) == (name == std::string("captured") ? 17 : 2));
    }

    for (auto name : {"futureInline", "insideInline", "futureConst", "futureGeneric", "futureDefault"}) {
        task = start(space, name, {}, "Int", nullptr, 0, "screen");
        replace(space, patch, YK_ERR_DENIED, name);
        finish(space, task);
        HOST_REQUIRE(intResult(space, task) == 5);
    }

    // 先由恢复点的逻辑类型保护嵌套实参，再由子帧中的实际见证保护，最后只剩 Int
    task = start(space, "nestedWitness", {}, "Int", nullptr, 0, "screen");
    replace(space, patch, YK_ERR_DENIED, "nested witness not yet constructed");
    HOST_REQUIRE(yk_task_step(space, task) == YK_OK && state(space, task) == YK_TASK_READY);
    replace(space, patch, YK_ERR_DENIED, "nested witness in the suspended child");
    HOST_REQUIRE(yk_task_step(space, task) == YK_OK && state(space, task) == YK_TASK_READY);
    replace(space, compileVm("effects", provider), YK_OK, "nested witness no longer live");
    finish(space, task);
    HOST_REQUIRE(intResult(space, task) == 2 && yk_task_release(space, task) == YK_OK);

    task = start(space, "stages", {}, "Int", nullptr, 0, "screen");
    replace(space, patch, YK_ERR_DENIED, "future call");
    HOST_REQUIRE(yk_task_step(space, task) == YK_OK && state(space, task) == YK_TASK_READY);
    auto* past = start(space, "past", {}, "Int", nullptr, 0, "screen");
    auto* stored = start(space, "stored", {}, "Int", nullptr, 0, "screen");
    auto* embedded = start(space, "pastEmbedded", {}, "Int", nullptr, 0, "screen");
    replace(space, patch, YK_OK, "past direct and embedded dependencies");
    finish(space, stored);
    HOST_REQUIRE(intResult(space, stored) == 5);
    finish(space, embedded);
    HOST_REQUIRE(intResult(space, embedded) == 11);
    finish(space, task);
    finish(space, past);
    HOST_REQUIRE(intResult(space, task) == 5 && intResult(space, past) == 5 && callInt(space, "effects", "value") == 9);
    replace(space, old, YK_OK, "completed task handles do not block replacement");
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
}

// 两个模块分别导入同一个存储模块，恢复路径只能沿存储中的闭包到达第三个模块
const std::string store = R"(namespace store
internal var saved: () -> Int = { 0 }
public fun install(run: () -> Int) { saved = run }
public fun readSaved(): Int = saved()
public fun readPlain(): Int = 37
public interface Relay {
    internal fun bridge(): Int
    internal fun viaDefault(): Int = fetch()
    internal fun self(): Relay
    internal fun fetch(): Int
    internal fun constant(): Int
}
public fun relay(r: Relay): Int = r.fetch()
public interface StoreSource {
    internal fun fetch(): Int
}
internal class SavedSource : StoreSource {
    public override fun fetch(): Int = saved()
}
public fun makeSource(): StoreSource = SavedSource()
)";

const std::string reader = R"(namespace reader
import store.*
@Native("steps.pause") internal suspend fun pauseNow()
internal class ReaderRelay : Relay {
    public override fun bridge(): Int = relay(this)
    public override fun self(): Relay = this
    public override fun fetch(): Int = readSaved()
    public override fun constant(): Int = 37
}
internal class PlainRelay : Relay {
    public override fun bridge(): Int = relay(this)
    public override fun self(): Relay = this
    public override fun fetch(): Int = 37
    public override fun constant(): Int = 37
}
internal val gate: Relay = ReaderRelay()
internal val plainGate: Relay = PlainRelay()
public suspend fun bridgePath(): Int {
    pauseNow()
    return gate.bridge()
}
public suspend fun defaultPath(): Int {
    pauseNow()
    return gate.viaDefault()
}
public suspend fun returnPath(): Int {
    pauseNow()
    return relay(gate.self())
}
public suspend fun savedPath(): Int {
    pauseNow()
    return readSaved()
}
public suspend fun plainPath(): Int {
    pauseNow()
    return readPlain() + gate.constant() + plainGate.viaDefault()
}
public suspend fun factoryPath(): Int {
    pauseNow()
    return makeSource().fetch()
}
)";

std::string ownerSource(int value) {
    return R"(namespace owner
import store.*
public fun setup(): Int {
    install { code() }
    return code()
}
public fun code(): Int = )" +
           std::to_string(value) + "\n";
}

template <typename Apply> void checkImportedRead(YkSpace* space, Apply apply) {
    HOST_REQUIRE(callInt(space, "owner", "setup") == 13);
    // 工厂返回私有实现，或方法把自身交回外部模块再次分派，都可能间接读取闭包
    for (auto name : {"savedPath", "factoryPath", "bridgePath", "defaultPath", "returnPath"}) {
        auto* task = start(space, name, {}, "Int", nullptr, 0, "reader");
        HOST_REQUIRE(state(space, task) == YK_TASK_READY && yk_gc_collect(space) == YK_OK);
        apply(YK_ERR_DENIED, name);
        HOST_REQUIRE(callInt(space, "owner", "code") == 13);
        finish(space, task);
        HOST_REQUIRE(intResult(space, task) == 13 && yk_task_release(space, task) == YK_OK);
    }

    auto* task = start(space, "plainPath", {}, "Int", nullptr, 0, "reader");
    HOST_REQUIRE(state(space, task) == YK_TASK_READY && yk_gc_collect(space) == YK_OK);
    apply(YK_OK, "plainPath");
    HOST_REQUIRE(callInt(space, "owner", "code") == 29);
    finish(space, task);
    HOST_REQUIRE(intResult(space, task) == 111 && yk_task_release(space, task) == YK_OK);
}

void checkImportedReadVm() {
    auto* space = newVmSpace();
    HOST_REQUIRE(bind_test_steps(space) == YK_OK);
    HOST_REQUIRE(loadVm(space, "store", store) == YK_OK);
    for (const auto& image : {compileVmWithDep("reader", reader, "store", store), compileVmWithDep("owner", ownerSource(13), "store", store)}) {
        HOST_REQUIRE(yk_space_load_module(space, image.data(), image.size(), nullptr, 0) == YK_OK);
    }
    auto patch = compileVmWithDep("owner", ownerSource(29), "store", store);
    checkImportedRead(space, [&](YkStatus status, const char* name) { replace(space, patch, status, name); });
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
}

void checkMixed() {
    const auto ui = readBytes(YK_CORO_DIR "/coro_ui.ykb");
    const auto io = readBytes(YK_CORO_DIR "/coro_io.ykb");
    for (bool ioVm : {false, true}) {
        auto* space = loadPair(true, ioVm);
        HOST_REQUIRE(callInt(space, "coro_ui", "setupCheck") == 13);
        auto* task = start(space, "resumeSaved", {}, "Int", nullptr, 0, "coro_io");
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
        replace(space, ui, YK_ERR_DENIED, ioVm ? "VM captured witness" : "AOT captured witness");
        finish(space, task);
        HOST_REQUIRE(intResult(space, task) == 2);
        task = start(space, "readAfterPause", {}, "Int", nullptr, 0, "coro_io");
        replace(space, ui, YK_ERR_DENIED, "the resumed code reads a global closure with a witness");
        finish(space, task);
        HOST_REQUIRE(intResult(space, task) == 2);
        task = start(space, "cleanAfterPause", {}, "Unit", nullptr, 0, "coro_io");
        HOST_REQUIRE(yk_task_cancel(space, task) == YK_OK);
        replace(space, ui, YK_ERR_DENIED, "pending cleanup reads a global closure with a witness");
        cancel(space, task);
        HOST_REQUIRE(callInt(space, "coro_io", "events") == 2);
        HOST_REQUIRE(callInt(space, "coro_io", "copyCheck") == 1);
        for (auto name : {"readBox", "readOptionalBox", "readObject", "readIndirect", "readVirtual"}) {
            task = start(space, name, {}, "Int", nullptr, 0, "coro_io");
            HOST_REQUIRE(state(space, task) == YK_TASK_READY && yk_gc_collect(space) == YK_OK);
            replace(space, ui, YK_ERR_DENIED, name);
            finish(space, task);
            HOST_REQUIRE(intResult(space, task) == 2);
        }
        for (auto name : {"readUnrelated", "readPlainVirtual"}) {
            task = start(space, name, {}, "Int", nullptr, 0, "coro_io");
            HOST_REQUIRE(state(space, task) == YK_TASK_READY && yk_gc_collect(space) == YK_OK);
            replace(space, ui, YK_OK, name);
            finish(space, task);
            HOST_REQUIRE(intResult(space, task) == 37);
        }
        task = start(space, "pastCheck", {}, "Int", nullptr, 0, "coro_io");
        replace(space, ui, YK_OK, "global closure is no longer needed by any suspended state");
        finish(space, task);
        HOST_REQUIRE(intResult(space, task) == 2);
        task = start(space, "readAfterPause", {}, "Int", nullptr, 0, "coro_io");
        HOST_REQUIRE(callInt(space, "coro_io", "clearCheck") == 3);
        replace(space, ui, YK_OK, "only the reachable slot at the safe point matters");
        finish(space, task);
        HOST_REQUIRE(intResult(space, task) == 3);
        // 同一对象的另一槽不读见证，但把接收者交给其他函数时仍须检查该调用的读取
        HOST_REQUIRE(callInt(space, "coro_ui", "setupCheck") == 13);
        task = start(space, "readEscapedSlot", {}, "Int", nullptr, 0, "coro_io");
        replace(space, ui, YK_ERR_DENIED, "receiver also passed to a function that reads the witness");
        finish(space, task);
        HOST_REQUIRE(intResult(space, task) == 39);
        task = start(space, "readOtherSlot", {}, "Int", nullptr, 0, "coro_io");
        replace(space, ui, YK_OK, "another method of the same receiver does not read the witness");
        finish(space, task);
        HOST_REQUIRE(intResult(space, task) == 37);

        // 预检不能执行单例初始化。首次恢复读取见证后，第二次恢复只读取缓存的整数
        const int before = callInt(space, "coro_io", "events");
        for (bool initialized : {false, true}) {
            task = start(space, "readOnce", {}, "Int", nullptr, 0, "coro_io");
            HOST_REQUIRE(state(space, task) == YK_TASK_READY && yk_gc_collect(space) == YK_OK);
            replace(space, ui, initialized ? YK_OK : YK_ERR_DENIED, initialized ? "singleton already initialized" : "singleton initializer reads the witness");
            HOST_REQUIRE(callInt(space, "coro_io", "events") == (initialized ? before * 10 + 7 : before));
            finish(space, task);
            HOST_REQUIRE(intResult(space, task) == 2 && yk_task_release(space, task) == YK_OK);
            HOST_REQUIRE(callInt(space, "coro_io", "events") == before * 10 + 7);
        }
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
        HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
    }

    for (bool uiVm : {false, true}) {
        auto* space = loadPair(uiVm, true);
        auto* task = start(space, "crossModuleResult");
        HOST_REQUIRE(stats(space).active == 3 && yk_gc_collect(space) == YK_OK);
        replace(space, io, YK_ERR_DENIED, "queued producer belongs to the VM provider");
        uint32_t steps;
        HOST_REQUIRE(yk_space_pump(space, 2, &steps) == YK_OK && steps == 2);
        replace(space, io, YK_ERR_DENIED, "producer suspended with a cross-module result");
        HOST_REQUIRE(yk_task_run(space, task) == YK_OK && intResult(space, task) == 42);
        HOST_REQUIRE(yk_task_release(space, task) == YK_OK && yk_gc_collect(space) == YK_OK);
        replace(space, io, YK_OK, "consumed cross-module result");

        task = start(space, "later");
        replace(space, io, YK_ERR_DENIED, "stored closure has a VM owner");
        HOST_REQUIRE(yk_task_step(space, task) == YK_OK && state(space, task) == YK_TASK_READY);
        replace(space, io, YK_ERR_DENIED, "executing closure has a VM frame");
        if (uiVm)
            replace(space, ui, YK_ERR_DENIED, "parent blocked by suspended closure");
        finish(space, task);
        HOST_REQUIRE(intResult(space, task) == 7);
        task = start(space, "cleanupOnly", {}, "Unit");
        replace(space, io, YK_ERR_DENIED, "cleanup imports another module");
        cancel(space, task);
        HOST_REQUIRE(callInt(space, "coro_io", "events") == 5);
        for (auto name : {"importedClosure", "embeddedClosure"}) {
            task = start(space, name);
            replace(space, io, YK_ERR_DENIED, name);
            finish(space, task);
            HOST_REQUIRE(intResult(space, task) == 5);
        }
        auto* local = start(space, "localClosure");
        auto* independent = start(space, "independent");
        replace(space, io, YK_OK, "retry after cleanup with an unrelated state in the same module");
        finish(space, independent);
        finish(space, local);
        HOST_REQUIRE(intResult(space, independent) == 13 && intResult(space, local) == 13);
        HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
    }
}

const std::string treeSource = R"(namespace tree
import std.coroutines.*
import effects.*

private var retained: Deferred<() -> Int>? = null

public suspend fun queued(): Int = coroutineScope {
    launch { mark() }
    10
}
public suspend fun parked(): Int = coroutineScope {
    launch {
        defer { mark() }
        delay(60000L)
    }
    20
}
public suspend fun receive(): Int = coroutineScope {
    val child = async { action(2) }
    retained = child
    val invoke = child.await()
    invoke()
}
public suspend fun readAgain(): Int {
    val invoke = retained!!.await()
    return invoke()
}
public fun clear(): Int { retained = null; return 0 }
)";

template <typename Update> void checkTreeUpdates(YkSpace* space, Update update) {
    const auto launchTree = [&](const char* name) { return start(space, name, {}, "Int", nullptr, 0, "tree"); };
    const auto complete = [&](YkTask* task, int expected) {
        HOST_REQUIRE(yk_task_run(space, task) == YK_OK && intResult(space, task) == expected);
        HOST_REQUIRE(yk_task_release(space, task) == YK_OK);
    };
    const auto reclaimed = [&] {
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
        uint32_t active = 0, aot = 0, vm = 0;
        ykrt_space_debug_version_stats(space, &active, &aot, &vm);
        HOST_REQUIRE(!aot && !vm);
    };

    // 父级只在等作用域结束，调用 effects 的块还在就绪队列，未生成任何子续体
    const int prior = callInt(space, "effects", "read");
    auto* task = launchTree("queued");
    HOST_REQUIRE(state(space, task) == YK_TASK_WAITING && stats(space).active == 2);
    for (int i : {11, 12}) {
        update("other", "public fun read(): Int = " + std::to_string(i) + "\n", YK_OK);
        HOST_REQUIRE(callInt(space, "other", "read") == i);
        reclaimed();
    }
    update("effects", editedProvider(), YK_ERR_DENIED);
    complete(task, 10);
    HOST_REQUIRE(callInt(space, "effects", "read") == prior + 1);
    update("effects", editedProvider(), YK_OK);
    reclaimed();

    task = launchTree("parked");
    uint32_t steps;
    HOST_REQUIRE(yk_space_pump(space, 1, &steps) == YK_OK && steps == 1);
    HOST_REQUIRE(yk_task_cancel(space, task) == YK_OK);
    update("effects", provider, YK_ERR_DENIED);
    HOST_REQUIRE(yk_task_run(space, task) == YK_OK && state(space, task) == YK_TASK_CANCELLED);
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK && callInt(space, "effects", "read") == prior + 2);
    update("effects", provider, YK_OK);
    reclaimed();

    // 启动前已取消的块没有待执行清理，不再依赖 effects
    task = launchTree("queued");
    HOST_REQUIRE(yk_task_cancel(space, task) == YK_OK);
    update("effects", editedProvider(), YK_OK);
    HOST_REQUIRE(yk_task_run(space, task) == YK_OK && state(space, task) == YK_TASK_CANCELLED);
    HOST_REQUIRE(yk_task_release(space, task) == YK_OK && callInt(space, "effects", "read") == prior + 2);
    update("effects", provider, YK_OK);
    reclaimed();

    // 子任务已结束，父级尚未消费包含旧版闭包的结果。消费后同一个 Deferred 可跨代重复等待
    task = launchTree("receive");
    HOST_REQUIRE(yk_space_pump(space, 1, &steps) == YK_OK && steps == 1 && state(space, task) == YK_TASK_READY && stats(space).active == 1);
    HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
    update("effects", editedProvider(), YK_ERR_DENIED);
    complete(task, 7);
    for (int i : {9, 5, 9}) {
        update("effects", i == 9 ? editedProvider() : provider, YK_OK);
        reclaimed();
        complete(launchTree("readAgain"), i + 2);
    }
    HOST_REQUIRE(callInt(space, "tree", "clear") == 0);
    reclaimed();
}

const std::string controls = R"(namespace controls
import std.coroutines.*

private var scope: CoroutineScope? = null
private var child: Job? = null
private var sum = 0

public suspend fun expose(): Int = coroutineScope {
    scope = this
    child = launch { sum += 1 }
    yield()
    42
}
public fun enqueue(): Int { scope!!.launch { sum += 10 }; return 1 }
public fun compute(): Int { scope!!.async { sum += 100; 42 }; return 1 }
public fun stopJob(): Int { child!!.cancel(); return 1 }
public fun stopScope(): Int { scope!!.cancel(); return 1 }
public fun touchAll(): Int = enqueue() + compute() + stopJob() + stopScope()
public fun total(): Int = sum
)";
const std::string probeImports = "import controls.*\n";
const std::string initialProbe = probeImports + "public fun value(): Int = 7\n";
constexpr const char* activeChange = "cannot change active tasks during hot replacement";

template <typename Update> void checkCandidateTasks(YkSpace* space, Update update) {
    auto expose = [&] { return start(space, "expose", {}, "Int", nullptr, 0, "controls"); };
    auto* owner = expose();
    for (auto operation : {"enqueue", "compute", "stopJob", "stopScope"}) {
        update("probe", probeImports + "private val n = " + operation + "()\npublic fun value(): Int = 7 + n\n", YK_ERR_PANIC);
        HOST_REQUIRE(callInt(space, "probe", "value") == 7 && callInt(space, "controls", "total") == 0);
        HOST_REQUIRE(stats(space).active == 2 && state(space, owner) == YK_TASK_READY);
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
    }
    // 普通同步调用仍能给活跃作用域添加任务。原任务和新任务各执行一次
    HOST_REQUIRE(callInt(space, "controls", "enqueue") == 1 && stats(space).active == 3);
    HOST_REQUIRE(yk_task_run(space, owner) == YK_OK && intResult(space, owner) == 42);
    HOST_REQUIRE(yk_task_release(space, owner) == YK_OK && callInt(space, "controls", "total") == 11);

    const auto closed = probeImports + "private val closed = touchAll()\n";
    update("probe", closed + "public fun value(): Int = 7 + closed\n", YK_OK);
    HOST_REQUIRE(!stats(space).active && callInt(space, "probe", "value") == 11);
    owner = expose();
    HOST_REQUIRE(yk_task_cancel(space, owner) == YK_OK);
    update("probe", closed + "private val cancelling = touchAll()\npublic fun value(): Int = 7 + closed + cancelling\n", YK_OK);
    HOST_REQUIRE(stats(space).active == 2 && callInt(space, "probe", "value") == 15);
    HOST_REQUIRE(yk_task_run(space, owner) == YK_OK && state(space, owner) == YK_TASK_CANCELLED);
    HOST_REQUIRE(yk_task_release(space, owner) == YK_OK && callInt(space, "controls", "total") == 11);
    HOST_REQUIRE(!stats(space).active && yk_gc_collect(space) == YK_OK);
}

void checkTreeVm() {
    auto* space = newVmSpace();
    HOST_REQUIRE(loadVm(space, "effects", provider) == YK_OK);
    HOST_REQUIRE(loadVm(space, "other", "public fun read(): Int = 1\n") == YK_OK);
    auto tree = compileVmWithDep("tree", treeSource, "effects", provider);
    HOST_REQUIRE(yk_space_load_module(space, tree.data(), tree.size(), nullptr, 0) == YK_OK);
    checkTreeUpdates(space, [&](const char* name, const std::string& source, YkStatus expected) { replace(space, compileVm(name, source), expected, name); });
    HOST_REQUIRE(loadVm(space, "controls", controls) == YK_OK);
    auto probe = compileVmWithDep("probe", initialProbe, "controls", controls);
    HOST_REQUIRE(yk_space_load_module(space, probe.data(), probe.size(), nullptr, 0) == YK_OK);
    checkCandidateTasks(space, [&](const char* name, const std::string& source, YkStatus expected) {
        replace(space, compileVmWithDep(name, source, "controls", controls), expected, name);
        if (expected == YK_ERR_PANIC)
            HOST_REQUIRE(lastError(space).find(activeChange) != std::string::npos);
    });
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
}

void checkDev() {
    auto* space = newVmSpace();
    bindScreen(space);
    auto* dev = yk_dev_session_create(space, nullptr);
    HOST_REQUIRE(dev);
    auto add = [&](const char* name, const std::string& source, const char* dep = nullptr) {
        const std::string file = std::string(name) + ".yk";
        YkSourceFile f{file.c_str(), source.data(), source.size()};
        YkDevModuleSpec spec{};
        spec.module_name = name;
        spec.memory_files = &f;
        spec.memory_file_count = 1;
        YkDevDepSpec edge{dep, 1};
        if (dep) {
            spec.deps = &edge;
            spec.dep_count = 1;
        }
        HOST_REQUIRE(yk_dev_add_bytecode_module(dev, &spec) == YK_OK);
    };
    add("effects", provider);
    add("screen", screen, "effects");
    add("tree", treeSource, "effects");
    add("controls", controls);
    add("probe", initialProbe, "controls");
    add("other", "public fun read(): Int = 1\n");
    add("store", store);
    add("reader", reader, "store");
    add("owner", ownerSource(13), "store");
    HOST_REQUIRE(yk_dev_load_modules(dev) == YK_OK);

    auto save = [&](const char* name, const std::string& source) {
        const std::string file = std::string(name) + ".yk";
        YkSourceFile f{file.c_str(), source.data(), source.size()};
        HOST_REQUIRE(yk_dev_set_module_sources(dev, name, &f, 1) == YK_OK);
        bool settled = false;
        HOST_REQUIRE(yk::dev::waitDevSessionQuiescent(dev, 30000, &settled) && settled);
    };
    auto poll = [&](YkDevStatus expected, const char* path = "update", const char* diagnostic = "suspended") {
        const YkDevEvent* ev = nullptr;
        auto status = yk_dev_poll(dev, &ev);
        if (status != expected)
            std::cerr << "[coroutine] dev " << path << " got " << status << " expected " << expected << " " << yk_dev_last_error(dev) << "\n";
        HOST_REQUIRE(status == expected && ev);
        if (status == YK_DEV_STATUS_RUNTIME_ERROR)
            HOST_REQUIRE(std::string(ev->message).find(diagnostic) != std::string::npos);
    };

    // 后台已签发候选，前台才出现挂起与取消，必须在当前安全点重看空间
    save("effects", editedProvider());
    auto* task = start(space, "cleanupPath", {}, "Unit", nullptr, 0, "screen");
    HOST_REQUIRE(yk_task_cancel(space, task) == YK_OK);
    poll(YK_DEV_STATUS_RUNTIME_ERROR);
    HOST_REQUIRE(yk_dev_generation(dev) == 1u && callInt(space, "effects", "value") == 5);
    cancel(space, task);
    HOST_REQUIRE(callInt(space, "effects", "read") == 1);
    save("effects", editedProvider());
    poll(YK_DEV_STATUS_APPLIED);
    HOST_REQUIRE(yk_dev_generation(dev) == 2u && callInt(space, "effects", "value") == 9);

    task = start(space, "resumePath", {}, "Int", nullptr, 0, "screen");
    save("other", "public fun read(): Int = 7\n");
    poll(YK_DEV_STATUS_APPLIED);
    HOST_REQUIRE(callInt(space, "other", "read") == 7);
    save("screen", screen + "public fun extra(): Int = 42\n");
    poll(YK_DEV_STATUS_RUNTIME_ERROR);
    finish(space, task);
    HOST_REQUIRE(intResult(space, task) == 9);
    save("screen", screen + "public fun extra(): Int = 42\n");
    poll(YK_DEV_STATUS_APPLIED);
    HOST_REQUIRE(yk_dev_generation(dev) == 4u && callInt(space, "screen", "extra") == 42);
    // 相同候选在定时等待、已投递未消费和等待取消清理时都必须依据当前状态复查
    auto* timer = start(space, "timed", {}, "Int", nullptr, 0, "screen");
    save("effects", provider);
    poll(YK_DEV_STATUS_RUNTIME_ERROR);
    cancel(space, timer);
    YkAsyncToken* token = nullptr;
    HOST_REQUIRE(yk_async_create(space, nullptr, nullptr, &token) == YK_OK);
    uint64_t id = yk_async_id(token);
    int64_t payload = 1;
    task = start(space, "pending", {"ULong"}, "Int", &id, sizeof(id), "screen");
    save("effects", provider);
    HOST_REQUIRE(yk_async_post(token, &payload, nullptr) == YK_OK);
    yk_async_release(token);
    poll(YK_DEV_STATUS_RUNTIME_ERROR);
    // 开发服务保留前一笔未应用的源码，先确认整批拒绝，再撤回相关修改使这一批只剩无关项
    save("other", "public fun read(): Int = 8\n");
    poll(YK_DEV_STATUS_RUNTIME_ERROR);
    HOST_REQUIRE(callInt(space, "other", "read") == 7 && yk_dev_generation(dev) == 4u);
    save("effects", editedProvider());
    poll(YK_DEV_STATUS_APPLIED);
    HOST_REQUIRE(yk_task_cancel(space, task) == YK_OK);
    save("effects", provider);
    poll(YK_DEV_STATUS_RUNTIME_ERROR);
    cancel(space, task);
    save("effects", provider);
    poll(YK_DEV_STATUS_APPLIED);
    HOST_REQUIRE(callInt(space, "effects", "value") == 5 && callInt(space, "other", "read") == 8);
    checkImportedRead(space, [&](YkStatus status, const char* name) {
        save("owner", ownerSource(29));
        poll(status == YK_OK ? YK_DEV_STATUS_APPLIED : YK_DEV_STATUS_RUNTIME_ERROR, name);
    });
    auto update = [&](const char* name, const std::string& source, YkStatus expected) {
        const auto before = yk_dev_generation(dev);
        save(name, source);
        poll(expected == YK_OK ? YK_DEV_STATUS_APPLIED : YK_DEV_STATUS_RUNTIME_ERROR, name, expected == YK_ERR_PANIC ? activeChange : "suspended");
        HOST_REQUIRE(yk_dev_generation(dev) == before + (expected == YK_OK));
    };
    checkTreeUpdates(space, update);
    checkCandidateTasks(space, update);
    const auto generation = yk_dev_generation(dev);
    save("other", "public suspend fun read(): Int = 7\n");
    poll(YK_DEV_STATUS_RESTART_REQUIRED);
    HOST_REQUIRE(yk_dev_generation(dev) == generation);
    yk_dev_session_destroy(dev);
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
}

} // namespace

int runCoroutineHotSwapTests() {
    int before = hosttest::failures();
    checkLinkContracts();
    checkInterfaceDefaults();
    checkStaticContracts();
    checkResultLifetime();
    checkReachability();
    checkImportedReadVm();
    checkTreeVm();
    checkDev();
    checkMixed();
    return hosttest::failures() - before;
}
