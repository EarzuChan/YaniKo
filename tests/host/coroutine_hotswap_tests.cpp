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
var count = 0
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

const val FOLDED: Int = 1 + OFFSET
fun helper(): Int = value()
public suspend fun futureInline(): Int {
    __yk_proto_yield()
    return plus(4)
}
public suspend fun insideInline(): Int {
    inside { __yk_proto_yield() }
    return 5
}
public suspend fun futureConst(): Int {
    __yk_proto_yield()
    return FOLDED
}
public suspend fun futureGeneric(): Int {
    __yk_proto_yield()
    return echo(5)
}
public suspend fun futureDefault(): Int {
    __yk_proto_yield()
    return defaulted()
}
public suspend fun pastEmbedded(): Int {
    val x = plus(echo(FOLDED)) + defaulted()
    __yk_proto_yield()
    return x
}
public suspend fun resumePath(): Int {
    __yk_proto_yield()
    return helper()
}
public suspend fun cleanupPath() {
    defer { mark() }
    __yk_proto_yield()
}
class Snapshot(val n: Int)
public suspend fun stored(): Int {
    val value = Snapshot(helper())
    __yk_proto_yield()
    return value.n
}
public suspend fun past(): Int {
    val n = helper()
    __yk_proto_yield()
    return n
}
public suspend fun stages(): Int {
    __yk_proto_yield()
    val n = helper()
    __yk_proto_yield()
    return n
}
class Link(val run: () -> Int) {
    var next: Link? = null
}
public suspend fun captured(): Int {
    val link = Link(action(12))
    link.next = link
    __yk_proto_yield()
    return link.next!!.run()
}
suspend fun <T : AnyRef> matches(x: AnyRef): Int {
    __yk_proto_yield()
    return if (x is T) 1 else 2
}
public suspend fun hidden(): Int = matches<Foreign>("x")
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
    auto check = [](const std::string& before, const std::string& after, const std::string& body) {
        const std::string prefix = "namespace ops\npublic class Holder<T>(val value: T)\n";
        const std::string consumer = "import ops.*\npublic suspend fun run(): Int {\n    " + body + "\n}\n";
        auto expected = compileVm("ops", prefix + before);
        auto different = compileVm("ops", prefix + after);
        auto image = compileVmWithDep("consumer", consumer, "ops", prefix + before);
        for (bool match : {false, true}) {
            auto* space = newVmSpace();
            const auto& providerImage = match ? expected : different;
            HOST_REQUIRE(yk_space_load_module(space, providerImage.data(), providerImage.size(), nullptr, 0) == YK_OK);
            if (match)
                replace(space, different, YK_ERR_BAD_MODULE, "callback declaration changed");
            auto status = yk_space_load_module(space, image.data(), image.size(), nullptr, 0);
            requireStatus(space, status, match ? YK_OK : YK_ERR_BAD_BYTECODE, "callback link contract");
            if (match) {
                auto* task = start(space, "run", nullptr, 0, "consumer");
                HOST_REQUIRE(intResult(space, task) == 33);
                HOST_REQUIRE(ykrt_coro_release(space, task) == YK_OK);
            }
            HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
        }
    };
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

void checkStaticContracts() {
    auto* space = newVmSpace();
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
    auto* task = start(space, "f", nullptr, 0, "capable");
    HOST_REQUIRE(intResult(space, task) == 1 && stats(space).frames_allocated == 0u);
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
}

// 任务已离开安全点的依赖集合。只由结果布局保留退役版本，释放结果后不再阻碍回收
void checkResultLifetime() {
    const std::string source = R"(@Align(64)
public struct Response(public val text: String, public val code: Int)
public suspend fun request(n: Int): Response {
    __yk_proto_yield()
    return Response("old-" + n, n)
}
public suspend fun number(): Int = 7
)";
    auto* space = newVmSpace();
    HOST_REQUIRE(loadVm(space, "results", source) == YK_OK);
    auto modified = source;
    modified.replace(modified.find("old-"), 4, "new-");
    auto patch = compileVm("results", modified);
    int32_t n = 23;
    auto* task = start(space, "request", &n, sizeof(n), "results");
    auto* scalar = start(space, "number", nullptr, 0, "results");
    auto* aborted = start(space, "request", &n, sizeof(n), "results");
    HOST_REQUIRE(ykrt_coro_cancel(space, aborted) == YK_OK);
    HOST_REQUIRE(ykrt_coro_step(space, aborted) == YK_OK);
    HOST_REQUIRE(state(space, aborted) == YK_TASK_CANCELLED);
    finish(space, task);
    replace(space, patch, YK_OK, "completed aggregate and cancelled handles");
    auto retired = [&]() {
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
        uint32_t activeAot = 0, retiredAot = 0, count = 0;
        ykrt_space_debug_version_stats(space, &activeAot, &retiredAot, &count);
        return count;
    };
    HOST_REQUIRE(retired() == 1u && retired() == 1u);
    struct alignas(64) Response {
        YkString* text;
        int32_t code;
    } result{};
    HOST_REQUIRE(ykrt_coro_result(space, task, &result, sizeof(result)) == YK_OK);
    HOST_REQUIRE(result.code == n && result.text && std::string(yk_string_data(result.text)) == "old-23");
    HOST_REQUIRE(ykrt_coro_release(space, task) == YK_OK);
    HOST_REQUIRE(retired() == 0u);
    HOST_REQUIRE(intResult(space, scalar) == 7 && state(space, aborted) == YK_TASK_CANCELLED);
    HOST_REQUIRE(ykrt_coro_release(space, scalar) == YK_OK && ykrt_coro_release(space, aborted) == YK_OK);
    task = start(space, "request", &n, sizeof(n), "results");
    finish(space, task);
    HOST_REQUIRE(ykrt_coro_result(space, task, &result, sizeof(result)) == YK_OK);
    HOST_REQUIRE(result.text && std::string(yk_string_data(result.text)) == "new-23");
    HOST_REQUIRE(ykrt_coro_release(space, task) == YK_OK);
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
}

void checkReachability() {
    auto* space = newVmSpace();
    HOST_REQUIRE(loadVm(space, "effects", provider) == YK_OK);
    HOST_REQUIRE(loadVm(space, "other", "public fun read(): Int = 1\n") == YK_OK);
    auto old = compileVmWithDep("screen", screen, "effects", provider);
    auto patch = compileVm("effects", editedProvider());
    auto unrelated = compileVm("other", "public fun read(): Int = 3\n");
    requireStatus(space, yk_space_load_module(space, old.data(), old.size(), nullptr, 0), YK_OK, "load screen");

    auto* task = start(space, "resumePath", nullptr, 0, "screen");
    replace(space, old, YK_ERR_DENIED, "frame owner");
    YkBytecodePatch both[] = {{unrelated.data(), unrelated.size()}, {patch.data(), patch.size()}};
    requireStatus(space, yk_space_hot_replace_modules(space, both, 2), YK_ERR_DENIED, "batch includes resume dependency");
    HOST_REQUIRE(ykrt_space_hot_swap_generation(space) == 0 && callInt(space, "other", "read") == 1);
    replace(space, unrelated, YK_OK, "unrelated edit");
    HOST_REQUIRE(callInt(space, "other", "read") == 3);
    finish(space, task);
    HOST_REQUIRE(intResult(space, task) == 5);

    task = start(space, "cleanupPath", nullptr, 0, "screen");
    replace(space, patch, YK_ERR_DENIED, "registered cleanup only");
    HOST_REQUIRE(ykrt_coro_cancel(space, task) == YK_OK);
    replace(space, patch, YK_ERR_DENIED, "pending cleanup");
    cancel(space, task);
    HOST_REQUIRE(callInt(space, "effects", "read") == 1);

    for (auto name : {"captured", "hidden"}) {
        task = start(space, name, nullptr, 0, "screen");
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
        replace(space, patch, YK_ERR_DENIED, name);
        replace(space, unrelated, YK_OK, "unrelated to captured dependency");
        finish(space, task);
        HOST_REQUIRE(intResult(space, task) == (name == std::string("captured") ? 17 : 2));
    }

    for (auto name : {"futureInline", "insideInline", "futureConst", "futureGeneric", "futureDefault"}) {
        task = start(space, name, nullptr, 0, "screen");
        replace(space, patch, YK_ERR_DENIED, name);
        finish(space, task);
        HOST_REQUIRE(intResult(space, task) == 5);
    }

    task = start(space, "stages", nullptr, 0, "screen");
    replace(space, patch, YK_ERR_DENIED, "future call");
    HOST_REQUIRE(ykrt_coro_step(space, task) == YK_OK && state(space, task) == YK_TASK_READY);
    auto* past = start(space, "past", nullptr, 0, "screen");
    auto* stored = start(space, "stored", nullptr, 0, "screen");
    auto* embedded = start(space, "pastEmbedded", nullptr, 0, "screen");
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

void checkMixed() {
    const auto ui = readBytes(YK_CORO_DIR "/coro_ui.ykb");
    const auto io = readBytes(YK_CORO_DIR "/coro_io.ykb");
    for (bool ioVm : {false, true}) {
        auto* space = loadPair(true, ioVm);
        HOST_REQUIRE(callInt(space, "coro_ui", "setupCheck") == 13);
        auto* task = start(space, "resumeSaved", nullptr, 0, "coro_io");
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
        replace(space, ui, YK_ERR_DENIED, ioVm ? "VM captured witness" : "AOT captured witness");
        finish(space, task);
        HOST_REQUIRE(intResult(space, task) == 2);
        replace(space, ui, YK_OK, "the same captured closure no longer belongs to a suspended frame");
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
        HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
    }

    for (bool uiVm : {false, true}) {
        auto* space = loadPair(uiVm, true);
        auto* task = start(space, "later");
        replace(space, io, YK_ERR_DENIED, "stored closure has a VM owner");
        HOST_REQUIRE(ykrt_coro_step(space, task) == YK_OK && state(space, task) == YK_TASK_READY);
        replace(space, io, YK_ERR_DENIED, "executing closure has a VM frame");
        if (uiVm)
            replace(space, ui, YK_ERR_DENIED, "parent blocked by suspended closure");
        finish(space, task);
        HOST_REQUIRE(intResult(space, task) == 7);
        task = start(space, "cleanupOnly");
        replace(space, io, YK_ERR_DENIED, "cleanup imports another module");
        cancel(space, task);
        HOST_REQUIRE(callInt(space, "coro_io", "events") == 5);
        auto* independent = start(space, "independent");
        replace(space, io, YK_OK, "retry after cleanup with an unrelated state in the same module");
        finish(space, independent);
        HOST_REQUIRE(intResult(space, independent) == 13);
        HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
    }
}

void checkDev() {
    auto* space = newVmSpace();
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
    add("other", "public fun read(): Int = 1\n");
    HOST_REQUIRE(yk_dev_load_modules(dev) == YK_OK);

    auto save = [&](const char* name, const std::string& source) {
        const std::string file = std::string(name) + ".yk";
        YkSourceFile f{file.c_str(), source.data(), source.size()};
        HOST_REQUIRE(yk_dev_set_module_sources(dev, name, &f, 1) == YK_OK);
        bool settled = false;
        HOST_REQUIRE(yk::dev::waitDevSessionQuiescent(dev, 30000, &settled) && settled);
    };
    auto poll = [&](YkDevStatus expected) {
        const YkDevEvent* ev = nullptr;
        auto status = yk_dev_poll(dev, &ev);
        if (status != expected)
            std::cerr << "[coroutine] dev got " << status << " expected " << expected << " " << yk_dev_last_error(dev) << "\n";
        HOST_REQUIRE(status == expected && ev);
        if (status == YK_DEV_STATUS_RUNTIME_ERROR)
            HOST_REQUIRE(std::string(ev->message).find("suspended") != std::string::npos);
    };

    // 后台已签发候选，前台才出现挂起与取消，必须在当前安全点重看空间
    save("effects", editedProvider());
    auto* task = start(space, "cleanupPath", nullptr, 0, "screen");
    HOST_REQUIRE(ykrt_coro_cancel(space, task) == YK_OK);
    poll(YK_DEV_STATUS_RUNTIME_ERROR);
    HOST_REQUIRE(yk_dev_generation(dev) == 1u && callInt(space, "effects", "value") == 5);
    cancel(space, task);
    HOST_REQUIRE(callInt(space, "effects", "read") == 1);
    save("effects", editedProvider());
    poll(YK_DEV_STATUS_APPLIED);
    HOST_REQUIRE(yk_dev_generation(dev) == 2u && callInt(space, "effects", "value") == 9);

    task = start(space, "resumePath", nullptr, 0, "screen");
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
    save("other", "public suspend fun read(): Int = 7\n");
    poll(YK_DEV_STATUS_RESTART_REQUIRED);
    HOST_REQUIRE(yk_dev_generation(dev) == 4u);
    yk_dev_session_destroy(dev);
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
}

} // namespace

int runCoroutineHotSwapTests() {
    int before = hosttest::failures();
    checkLinkContracts();
    checkStaticContracts();
    checkResultLifetime();
    checkReachability();
    checkDev();
    checkMixed();
    return hosttest::failures() - before;
}
