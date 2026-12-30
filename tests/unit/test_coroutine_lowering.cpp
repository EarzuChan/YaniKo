#include "module_support.hpp"
#include "backend/c11_emitter.hpp"

#include <source_location>

namespace {

yk::LirModule lowerScript(const std::string& source) {
    yk::DiagnosticEngine diag("app.yk");
    auto hir = checkWithStd("app", "app.yk", {{"app", "app.yk", false, true, source}}, diag);
    if (diag.hasErrors())
        throw yk::test::TestFailure(diag.items().front().message);
    return yk::Lowering().lower(hir);
}

const yk::LirFunction& findBody(const yk::LirModule& mod, std::string_view name) {
    for (auto& fn : mod.functions)
        if (!fn.isImported && fn.name == name)
            return fn;
    throw yk::test::TestFailure("missing LIR function " + std::string(name));
}

// 完整标准库含挂起声明。同步消费方不得生成挂起实现、恢复点或实际的挂起导入
void checkSynchronous(const yk::LirModule& mod) {
    for (const auto& fn : mod.functions) {
        YK_ASSERT_TRUE(fn.coroStates.empty());
        if (fn.isSuspend)
            YK_ASSERT_TRUE(fn.isImported && fn.declarationModule == "std" && fn.blocks.empty());
    }
    for (const auto& imported : mod.imports)
        YK_ASSERT_FALSE(mod.functions.at(imported.funcId).isSuspend);
    YK_ASSERT_FALSE(std::ranges::any_of(mod.nativeRequirements, [](const auto& req) { return req.isSuspend; }));
}

void checkEntryReads(const yk::LirModule& mod, const YkVmModule& loaded) {
    YK_ASSERT_EQ(loaded.coro_entry_count, mod.coroReads.size());
    size_t i = 0;
    for (const auto& [id, list] : mod.coroReads) {
        const auto& entry = loaded.coro_entries[i++];
        YK_ASSERT_EQ(entry.entry, id);
        YK_ASSERT_EQ(entry.count, list.size());
        for (size_t j = 0; j < list.size(); ++j) {
            const auto& read = entry.reads[j];
            YK_ASSERT_EQ(read.kind, static_cast<uint8_t>(list[j].kind));
            YK_ASSERT_EQ(read.index, list[j].index);
            if (read.kind == YK_CORO_READ_DISPATCH) {
                YK_ASSERT_EQ(read.iface_id, list[j].ifaceId);
                YK_ASSERT_EQ(read.method, list[j].method);
            } else {
                YK_ASSERT_EQ(read.gc_type == nullptr, read.kind == YK_CORO_READ_IMPORT || read.kind == YK_CORO_READ_MODULE);
            }
        }
    }
}

} // namespace

YK_TEST(suspend_lir_liveness_and_registration) {
    const auto mod = lowerScript(R"(
@Native("test.pause")
internal suspend fun pauseNow()

@Align(64)
public struct Cell(internal val text: String, internal val n: Int)
internal var trace = 0

internal suspend fun leaf(n: Int): Cell {
    pauseNow()
    return Cell("answer", n)
}

public suspend fun run(a: String, dead: String, c: Cell): Int {
    trace = dead.length
    pauseNow()
    defer { trace = a.length }
    val b = leaf(c.n)
    pauseNow()
    return c.n + b.n
}
)");
    const auto& fn = findBody(mod, "run");
    YK_ASSERT_TRUE(fn.isSuspend && findBody(mod, "leaf").isSuspend);
    YK_ASSERT_TRUE(std::ranges::any_of(mod.hostExportFuncs, [&](const auto& hf) { return hf.shortName == "run" && hf.isSuspend && hf.exportSymbolKey == fn.exportSymbolKey && hf.sigHash == fn.sigHash; }));
    YK_ASSERT_EQ(fn.coroStates.size(), 3u);
    const auto& first = fn.coroStates.front();
    const auto& middle = fn.coroStates[1];
    const auto& last = fn.coroStates.back();
    const auto& pause = fn.blocks.at(first.block).insts.back();
    YK_ASSERT_TRUE(pause.op == yk::LirOp::Call);
    YK_ASSERT_TRUE(mod.functions.at(pause.targetId).isNative && mod.functions.at(pause.targetId).isSuspend);
    YK_ASSERT_EQ(first.slots.size(), 2u);
    YK_ASSERT_EQ(middle.slots.size(), 2u);
    YK_ASSERT_EQ(last.slots.size(), 3u);
    for (auto& s : fn.coroStates) {
        YK_ASSERT_EQ(s.slots[0].local, 0u);
        YK_ASSERT_EQ(s.slots[1].local, 2u);
        YK_ASSERT_EQ(s.slots[1].offset, 64u);
        YK_ASSERT_EQ(s.payloadAlign, 64u);
        YK_ASSERT_TRUE(fn.blocks.at(s.block).term.kind == yk::LirTerm::Kind::Suspend);
    }
    YK_ASSERT_EQ(middle.resultOffset, 128u);
    YK_ASSERT_EQ(middle.payloadSize, 192u);
    const auto& before = fn.blocks[first.block].term;
    const auto& after = fn.blocks[middle.block].term;
    YK_ASSERT_TRUE(fn.blocks[before.targetFalse].term.kind == yk::LirTerm::Kind::Cancel);
    YK_ASSERT_EQ(fn.blocks[after.targetFalse].term.targetTrue, before.targetFalse);
    YK_ASSERT_EQ(after.targetFalse, fn.blocks[last.block].term.targetFalse);
}

YK_TEST(suspend_lir_writeback_and_calls) {
    auto mod = lowerScript(R"(
internal struct Box(internal var n: Int) {
    internal inline mutating fun change(block: () -> Unit) {
        n += 1
        block()
    }
}
internal suspend fun simple(): Int = 7
internal suspend fun run(): Int {
    val boxes = arrayOf(Box(10))
    suspend fun inner(): Int = simple()
    val action: suspend () -> Int = { inner() }
    boxes[0].change { action() }
    return boxes[0].n
}
)");
    const auto& run = findBody(mod, "run");
    YK_ASSERT_EQ(run.coroStates.size(), 1u);
    const auto& bb = run.blocks[run.coroStates.front().block];
    YK_ASSERT_TRUE(bb.insts.back().op == yk::LirOp::CallClosure);
    YK_ASSERT_CONTAINS(run.blocks[bb.term.targetFalse].label, "cancel_writeback");
    const auto& simple = findBody(mod, "simple");
    YK_ASSERT_TRUE(simple.isSuspend && simple.coroStates.empty());
    size_t staticSites = 0;
    for (const auto& fn : mod.functions)
        for (const auto& state : fn.coroStates)
            if (fn.blocks[state.block].insts.back().op == yk::LirOp::Call)
                ++staticSites;
    YK_ASSERT_EQ(staticSites, 2u);
}

YK_TEST(suspend_writeback_registration_follows_arguments) {
    const auto mod = lowerScript(R"(
@Native("test.pause")
internal suspend fun pauseNow()

internal struct Count(internal var n: Int) {
    internal inline mutating fun shift(x: Int, block: () -> Unit) {
        n += x
        block()
    }
}
internal suspend fun argument(): Int {
    pauseNow()
    return 1
}
internal suspend fun update(): Int {
    val items = arrayOf(Count(7))
    items[argument() - 1].shift(argument()) { pauseNow() }
    return items[0].n
}
)");
    const auto& fn = findBody(mod, "update");
    YK_ASSERT_EQ(fn.coroStates.size(), 3u);
    auto cancelled = [&](size_t state) -> const yk::LirBlock& {
        const auto& point = fn.blocks.at(fn.coroStates.at(state).block);
        return fn.blocks.at(point.term.targetFalse);
    };
    YK_ASSERT_TRUE(cancelled(0).term.kind == yk::LirTerm::Kind::Cancel);
    YK_ASSERT_EQ(cancelled(1).id, cancelled(0).id);
    const auto& cleanup = cancelled(2);
    YK_ASSERT_TRUE(cleanup.term.kind == yk::LirTerm::Kind::Jump && cleanup.term.targetTrue == cancelled(0).id);
    YK_ASSERT_EQ(cleanup.insts.size(), 1u);
    YK_ASSERT_TRUE(cleanup.insts[0].op == yk::LirOp::RawArraySet);
}

YK_TEST(suspend_borrowed_receiver_has_no_standalone_entry) {
    auto mod = lowerScript(R"(
@Native("test.pause")
internal suspend fun pauseNow()

internal struct Count(internal var value: Int) {
    internal inline mutating suspend fun advance() {
        pauseNow()
        value += 1
    }
}
public suspend fun call(): Int {
    var x = Count(0)
    x.advance()
    return x.value
}
)");
    YK_ASSERT_EQ(findBody(mod, "call").coroStates.size(), 1u);
    for (const auto& fn : mod.functions)
        YK_ASSERT_FALSE(fn.isSuspend && fn.firstParamIsMutatingRef);
}

YK_TEST(suspend_external_arguments_keep_values_until_native_call) {
    const auto mod = lowerScript(R"(
@Native("test.delta")
internal suspend fun delta(): Int

@External("yk_ext_test.dll", name = "yk_ext_inc_i32")
internal fun increment(@MutablePointer value: Int, amount: Int)

@External("yk_ext_test.dll", name = "yk_ext_sum_i32_ptr_opt")
internal fun sum(@Pointer data: Slice<Int>, count: Int): Int

internal suspend fun update(data: Array<Int>, index: Int) {
    increment(data[index], delta())
}

internal suspend fun read(data: Array<Int>): Int = sum(data.slice(1, 1), delta())
)");
    for (bool mutating : {true, false}) {
        const auto& fn = findBody(mod, mutating ? "update" : "read");
        YK_ASSERT_EQ(fn.coroStates.size(), 1u);
        const auto& point = fn.coroStates.front();
        const auto& call = fn.blocks.at(point.block);
        const auto& resume = fn.blocks.at(call.term.targetTrue);
        const auto& cancel = fn.blocks.at(call.term.targetFalse);
        YK_ASSERT_TRUE(cancel.insts.empty() && cancel.term.kind == yk::LirTerm::Kind::Cancel);
        YK_ASSERT_TRUE(!resume.insts.empty() && resume.insts.front().op == yk::LirOp::Call);
        const auto& external = mod.functions.at(resume.insts.front().targetId);
        YK_ASSERT_TRUE(external.isExternal && !external.isSuspend);
        YK_ASSERT_EQ(point.slots.size(), mutating ? 3u : 1u);
        const auto firstArg = resume.insts.front().args.at(0);
        YK_ASSERT_EQ(point.slots.back().local, firstArg);
        YK_ASSERT_EQ(fn.locals.at(firstArg).type, external.paramTypes.front());
        if (mutating) {
            // 仅存所有者、下标和按值副本，原生调用结束后才写回
            YK_ASSERT_EQ(point.slots[0].local, 0u);
            YK_ASSERT_EQ(point.slots[1].local, 1u);
            const auto& store = resume.insts.back();
            YK_ASSERT_TRUE(store.op == yk::LirOp::RawArraySet && store.lhs == 0u && store.rhs == 1u && store.args.at(0) == firstArg);
        }
    }
}

YK_TEST(suspend_lir_sync_compatibility) {
    const auto mod = lowerScript("public fun ordinary(v: Int): Int = v + 1");
    YK_ASSERT_FALSE(mod.coroReads.contains(findBody(mod, "ordinary").id));
    // std 在使用方特化的数组虚方法仍可依赖 std 自身，例如 toString 调用 ByteStringBuilder
    for (const auto& entry : mod.coroReads)
        for (const auto& read : entry.second) {
            if (read.kind == yk::LirCoroRead::Kind::Import)
                YK_ASSERT_EQ(mod.imports.at(read.index).moduleName, "std");
            else {
                YK_ASSERT_TRUE(read.kind == yk::LirCoroRead::Kind::Module);
                YK_ASSERT_EQ(mod.requiredDepModules.at(read.index), "std");
            }
        }
    checkSynchronous(mod);
}

YK_TEST(suspend_roots_in_synchronous_provider) {
    // 此模块没有挂起声明，别的模块恢复后仍可通过动态入口读取本模块状态
    auto mod = lowerScript(R"(
internal val prefix = "a"
internal object Cache { internal val label = "b" }
internal interface Run { internal fun run(): Int }
internal class Worker : Run { internal override fun run(): Int = prefix.length }
internal fun helper(): Int = Cache.label.length
public fun make(): () -> Int = { helper() }
)");
    using Kind = yk::LirCoroRead::Kind;
    YK_ASSERT_FALSE(mod.coroReads.contains(findBody(mod, "helper").id));
    bool closure = false;
    bool method = false;
    checkSynchronous(mod);
    for (const auto& fn : mod.functions) {
        auto it = mod.coroReads.find(fn.id);
        if (it == mod.coroReads.end())
            continue;
        YK_ASSERT_FALSE(it->second.empty());
        if (fn.isClosureEntry)
            closure |= it->second.front().kind == Kind::Singleton;
        if (!fn.isClosureEntry && !fn.isExported)
            method |= it->second.front().kind == Kind::Global;
    }
    YK_ASSERT_TRUE(closure && method);
}

YK_TEST(suspend_entry_dependencies_in_synchronous_provider) {
    yk::DiagnosticEngine diag("app.yk");
    const std::string lib = R"(
namespace lib
public const val MAGIC: Int = 11
public inline fun increment(n: Int): Int = n + 1
public fun <T> pass(value: T): T = value
)";
    const std::string model = "namespace model\npublic struct Item(public val n: Int)\n";
    const std::string app = R"(
import lib.MAGIC
import lib.increment
import lib.pass
import model.Item

public class Chain(public val tail: Chain?, public val item: Item)
public fun fromLayout(chain: Chain): Int = 7
public fun fromConst(): Int = MAGIC
public fun fromInline(n: Int): Int = increment(n)
public fun fromSpecialization(n: Int): Int = pass(n)
public fun unrelated(): Int = 9
)";
    const auto hir = checkWithStd("app", "app.yk", {{"lib", "lib.yk", true, true, lib}, {"model", "model.yk", true, true, model}, {"app", "app.yk", false, true, app}}, diag, {});
    if (diag.hasErrors())
        throw yk::test::TestFailure(diag.items().front().message);
    YK_ASSERT_FALSE(hir.usesSuspend);
    const auto mod = yk::Lowering().lower(hir);
    checkSynchronous(mod);
    YK_ASSERT_FALSE(mod.coroReads.contains(findBody(mod, "unrelated").id));
    auto check = [&](std::string_view name, std::string_view module) {
        const auto& reads = mod.coroReads.at(findBody(mod, name).id);
        YK_ASSERT_EQ(reads.size(), 1u);
        YK_ASSERT_TRUE(reads.front().kind == yk::LirCoroRead::Kind::Module);
        YK_ASSERT_EQ(mod.requiredDepModules.at(reads.front().index), module);
    };
    check("fromLayout", "model");
    check("fromConst", "lib");
    check("fromInline", "lib");
    check("fromSpecialization", "lib");
    const auto bytes = yk::emitBytecode(mod, diag);
    YK_ASSERT_FALSE(diag.hasErrors());
    char error[512]{};
    std::unique_ptr<YkVmModule, decltype(&ykvm_free_module)> loaded(ykvm_load_module(bytes.data(), bytes.size(), error, sizeof(error)), ykvm_free_module);
    if (!loaded)
        throw yk::test::TestFailure(error);
    checkEntryReads(mod, *loaded);
    YK_ASSERT_CONTAINS(yk::emitC11(mod).cSource, "YK_CORO_READ_MODULE");
}

YK_TEST(suspend_plugin_context_parameter_contracts) {
    auto compile = [](const std::string& type, const std::string& value, const std::string& method) {
        const std::string source = "namespace lib\npublic annotation class Trace\npublic class Box<T : AnyRef>\npublic class Tag\npublic fun context(): " + type + " = " + value + "\npublic fun enter(n: " + type +
                                   ") {}\npublic fun leave(n: " + type + ") {}\npublic class Worker { " + method + " }\n";
        yk::DiagnosticEngine diag("lib.yk");
        yk::Lexer lexer(source, diag);
        yk::Parser parser(lexer.tokenize(), diag);
        auto ast = parser.parseModule();
        yk::TypeChecker checker("lib", "lib.yk", diag);
        yk::ModulePlan plan;
        auto hir = yk::runPlugins(checker, {{"lib", "lib.yk", false, true, &ast}}, {yk_memory_context(), 1}, diag, plan, {});
        if (diag.hasErrors())
            throw yk::test::TestFailure(diag.items().front().message);
        auto mod = yk::Lowering().lower(hir);
        auto it = std::ranges::find_if(mod.functions, [](const auto& fn) { return fn.name.ends_with(".work"); });
        YK_ASSERT_TRUE(it != mod.functions.end() && it->isExported && it->isSuspend);
        YK_ASSERT_EQ(it->paramTypes.size(), 2u);
        return std::move(*it);
    };
    // 改变参数来源，即使两个物理签名仍为 (Worker, Int) 也必须拒绝迁移
    const std::string traced = "@Trace public suspend fun work(): Int = 7";
    const auto explicitArg = compile("Int", "2", "public suspend fun work(n: Int): Int = n");
    const auto hidden = compile("Int", "2", traced);
    YK_ASSERT_TRUE(explicitArg.migCallSigHash != hidden.migCallSigHash);
    YK_ASSERT_TRUE(explicitArg.migVSlotSigHash != hidden.migVSlotSigHash);

    // 泛型隐藏参数没有出现在源码签名中，仍须逐一核对共享的引用实参
    const auto text = compile("Box<String>", "Box<String>()", traced);
    const auto tag = compile("Box<Tag>", "Box<Tag>()", traced);
    YK_ASSERT_EQ(text.exportSymbolKey, tag.exportSymbolKey);
    YK_ASSERT_TRUE(text.sigHash != tag.sigHash);
    YK_ASSERT_TRUE(text.migCallSigHash != tag.migCallSigHash);
}

YK_TEST(suspend_imported_default_dispatch_and_plugin_context) {
    const std::string lib = R"(
namespace lib
public annotation class Trace
public fun context(): Int = 2
public fun enter(n: Int) {}
public fun leave(n: Int) {}
public interface Fetch {
    @Trace
    public fun answer(x: Int): Int = x + 3
    @Trace
    public suspend fun later(x: Int): Int = x + 7
}
)";
    const std::string app = R"(
import lib.*
internal class Local : Fetch
internal class Another : Fetch
@Native("test.pause")
internal suspend fun pauseNow()
public fun read(source: Fetch): Int = source.answer(3)
public suspend fun readLater(source: Fetch): Int {
    pauseNow()
    return source.later(1)
}
)";
    for (bool plugin : {false, true}) {
        yk::DiagnosticEngine diag("app.yk");
        auto parse = [&](const std::string& source) {
            yk::Lexer lexer(source, diag);
            yk::Parser parser(lexer.tokenize(), diag);
            return parser.parseModule();
        };
        auto libAst = parse(lib);
        auto appAst = parse(app);
        yk::ModulePlan libPlan, appPlan;
        if (plugin) {
            yk::TypeChecker checker("lib", "lib.yk", diag);
            yk::runPlugins(checker, {{"lib", "lib.yk", false, true, &libAst}}, {yk_memory_context(), 1}, diag, libPlan, {});
        }
        const std::vector<yk::ModuleFileInput> files{{"lib", "lib.yk", true, true, &libAst}, {"app", "app.yk", false, true, &appAst}};
        yk::TypeChecker checker("app", "app.yk", diag);
        const yk::ModulePlan* plans[]{&libPlan};
        const auto hir = plugin ? yk::runPlugins(checker, files, {}, diag, appPlan, plans) : checker.checkFiles(files);
        if (diag.hasErrors())
            throw yk::test::TestFailure(diag.items().front().message);
        const auto mod = yk::Lowering().lower(hir);
        auto readsImport = [](const auto& reads, uint32_t index) { return std::ranges::any_of(reads, [&](const auto& read) { return read.kind == yk::LirCoroRead::Kind::Import && read.index == index; }); };
        std::vector<uint32_t> entries;
        size_t classes = 0;
        for (const auto& info : mod.types.allTypes()) {
            if (info.kind != yk::TypeKind::Class || info.itable.empty())
                continue;
            ++classes;
            if (entries.empty())
                entries = info.itable.front().methodFuncIds;
            YK_ASSERT_TRUE(entries == info.itable.front().methodFuncIds);
        }
        YK_ASSERT_EQ(classes, 2u);
        YK_ASSERT_EQ(entries.size(), 2u);
        for (uint32_t id : entries) {
            const auto& fn = mod.functions.at(id);
            YK_ASSERT_FALSE(fn.isImported || fn.isExported);
            const auto& call = fn.blocks.at(0).insts.at(0);
            YK_ASSERT_TRUE(call.op == yk::LirOp::CallImport);
            YK_ASSERT_EQ(call.args.size(), plugin ? 3u : 2u);
            for (size_t i = 0; i < call.args.size(); ++i)
                YK_ASSERT_EQ(call.args[i], i);
            const auto& target = mod.functions.at(mod.imports.at(call.targetId).funcId);
            YK_ASSERT_TRUE(target.isImported && target.isSuspend == fn.isSuspend && target.paramTypes == fn.paramTypes);
            YK_ASSERT_EQ(fn.migVSlotSigHash, target.migVSlotSigHash);
            YK_ASSERT_EQ(fn.coroStates.size(), fn.isSuspend ? 1u : 0u);
            YK_ASSERT_TRUE(readsImport(mod.coroReads.at(id), call.targetId));
            const auto& caller = findBody(mod, fn.isSuspend ? "readLater" : "read");
            YK_ASSERT_TRUE(readsImport(mod.coroReads.at(caller.id), call.targetId));
            if (fn.isSuspend)
                YK_ASSERT_TRUE(readsImport(caller.coroStates.at(0).reads, call.targetId));
        }
    }
}

YK_TEST(suspend_virtual_read_respects_receiver_origin) {
    const auto mod = lowerScript(R"(
@Native("test.pause")
internal suspend fun pauseNow()

internal val secret = "private"
internal interface Probe { internal fun read(): Int }
internal class Sensitive : Probe { public override fun read(): Int = secret.length }
internal class Harmless : Probe { public override fun read(): Int = 37 }
internal val selected: Probe = Harmless()
internal var changeable: Probe = Harmless()
public fun stable(): Int {
    val copy = selected
    return copy.read()
}
public suspend fun after(): Int {
    pauseNow()
    return selected.read()
}
public suspend fun future(): Int {
    pauseNow()
    val created: Probe = Sensitive()
    return created.read()
}
public suspend fun changed(): Int {
    pauseNow()
    changeable = Sensitive()
    return changeable.read()
}
public suspend fun reassigned(): Int {
    pauseNow()
    var copy: Probe = selected
    copy = Sensitive()
    return copy.read()
}
)");
    auto globals = [&](const auto& reads) {
        std::vector<std::string> names;
        for (const auto& read : reads)
            if (read.kind == yk::LirCoroRead::Kind::Global || read.kind == yk::LirCoroRead::Kind::Dispatch)
                names.push_back(mod.globals.at(read.index).name);
        std::ranges::sort(names);
        return names;
    };
    auto check = [&](std::string_view name, std::vector<std::string> expected) {
        const auto& fn = findBody(mod, name);
        YK_ASSERT_TRUE(globals(mod.coroReads.at(fn.id)) == expected);
        if (fn.isSuspend)
            YK_ASSERT_TRUE(globals(fn.coroStates.at(0).reads) == expected);
    };
    check("stable", {"selected"});
    check("after", {"selected"});
    check("future", {"secret"});
    check("changed", {"changeable", "secret"});
    check("reassigned", {"secret", "selected"});
    for (auto name : {"stable", "after"}) {
        const auto& fn = findBody(mod, name);
        const auto& receiver = mod.coroReads.at(fn.id).front();
        YK_ASSERT_TRUE(receiver.kind == yk::LirCoroRead::Kind::Dispatch && receiver.ifaceId && receiver.method == 0);
        if (fn.isSuspend)
            YK_ASSERT_TRUE(fn.coroStates.at(0).reads.at(0).kind == yk::LirCoroRead::Kind::Dispatch);
    }
    yk::DiagnosticEngine diag("app.yk");
    auto data = yk::emitBytecode(mod, diag);
    char error[512]{};
    std::unique_ptr<YkVmModule, decltype(&ykvm_free_module)> loaded(ykvm_load_module(data.data(), data.size(), error, sizeof(error)), ykvm_free_module);
    if (!loaded)
        throw yk::test::TestFailure(error);
    checkEntryReads(mod, *loaded);
    YK_ASSERT_CONTAINS(yk::emitC11(mod).cSource, "YK_CORO_READ_DISPATCH");
}

YK_TEST(suspend_entry_reads_and_post_wait_roots) {
    yk::DiagnosticEngine diag("app.yk");
    const std::string lib = "namespace lib\npublic fun ready(): Int = 9\n";
    const std::string app = R"(
import lib.ready

@Native("test.pause")
internal suspend fun pauseNow()

internal val prefix = "x"
internal val previous = "y"
internal val pending: () -> Int = { prefix.length }
internal var counter = 0

internal object Cache { internal val label = prefix }
public interface Run { public fun run(): Int }
internal class Reader : Run { public override fun run(): Int = prefix.length }
public fun viaDispatch(job: Run): Int = job.run()
public fun viaSingleton(): Int = Cache.label.length
public fun viaClosure(): () -> Int = { prefix.length }
public fun plain(): Int = counter
public fun first(n: Int): Int = if (n == 0) prefix.length else second(n - 1)
public fun second(n: Int): Int = if (n == 0) ready() else first(n - 1)
public fun route(n: Int): Int = first(n) + second(n) + ready()
public suspend fun later(): Int {
    val n = previous.length
    pauseNow()
    defer { counter = pending() }
    return n + route(2)
}
)";
    auto hir = checkWithStd("app", "app.yk", {{"lib", "lib.yk", true, true, lib}, {"app", "app.yk", false, true, app}}, diag);
    if (diag.hasErrors())
        throw yk::test::TestFailure(diag.items().front().message);
    const auto mod = yk::Lowering().lower(hir);
    using Kind = yk::LirCoroRead::Kind;
    auto reads = [&](std::string_view name) -> const auto& { return mod.coroReads.at(findBody(mod, name).id); };
    YK_ASSERT_FALSE(mod.coroReads.contains(findBody(mod, "plain").id));
    for (auto name : {"first", "second", "route"}) {
        const auto& list = reads(name);
        YK_ASSERT_EQ(list.size(), 2u);
        YK_ASSERT_TRUE(list[0].kind == Kind::Global && list[1].kind == Kind::Import);
        YK_ASSERT_EQ(mod.imports.at(list[1].index).moduleName, std::string("lib"));
    }
    const auto prefix = reads("route")[0].index;
    for (auto name : {"viaClosure", "viaDispatch"}) {
        const auto& list = reads(name);
        YK_ASSERT_TRUE(list[0].kind == Kind::Global && list[0].index == prefix);
    }
    const auto& singleton = reads("viaSingleton");
    YK_ASSERT_TRUE(singleton.size() == 1 && singleton.front().kind == Kind::Singleton);
    const auto& init = mod.coroReads.at(mod.singletons.at(singleton.front().index).initFuncId);
    YK_ASSERT_TRUE(init.front().kind == Kind::Global && init.front().index == prefix);
    bool lifted = false;
    for (const auto& fn : mod.functions) {
        if (!fn.isClosureEntry || !mod.coroReads.contains(fn.id))
            continue;
        const auto& list = mod.coroReads.at(fn.id);
        lifted |= list.front().kind == Kind::Global && list.front().index == prefix;
    }
    YK_ASSERT_TRUE(lifted);
    const auto& state = findBody(mod, "later").coroStates.at(0);
    YK_ASSERT_EQ(reads("later").size(), 4u);
    YK_ASSERT_EQ(state.reads.size(), 3u);
    YK_ASSERT_TRUE(state.reads[0].kind == Kind::Global && state.reads[1].kind == Kind::Global && state.reads[2].kind == Kind::Import);
    YK_ASSERT_TRUE(state.reads[0].index < state.reads[1].index);
    YK_ASSERT_EQ(state.reads[2].index, reads("route")[1].index);
    auto bytes = yk::emitBytecode(mod, diag);
    YK_ASSERT_FALSE(diag.hasErrors());
    char error[512]{};
    std::unique_ptr<YkVmModule, decltype(&ykvm_free_module)> loaded(ykvm_load_module(bytes.data(), bytes.size(), error, sizeof(error)), ykvm_free_module);
    if (!loaded)
        throw yk::test::TestFailure(error);
    checkEntryReads(mod, *loaded);
}

YK_TEST(suspend_index_keeps_imported_mutating_inline_body) {
    yk::DiagnosticEngine diag("app.yk");
    const std::string lib = "namespace effects\npublic inline mutating fun Pair<Int, Int>.head(): Int = this.first\n";
    const std::string app = R"(
import effects.head

@Native("test.pause")
internal suspend fun pauseNow()

internal suspend fun index(): Int {
    pauseNow()
    return 0
}
public suspend fun lookup(): Int {
    val pairs = arrayOf(Pair(7, 8))
    val answer = pairs[index()].head()
    pauseNow()
    return answer
}
)";
    auto hir = checkWithStd("app", "app.yk", {{"effects", "lib.yk", true, true, lib}, {"app", "app.yk", false, true, app}}, diag);
    if (diag.hasErrors())
        throw yk::test::TestFailure(diag.items().front().message);
    const auto mod = yk::Lowering().lower(hir);
    const auto& states = findBody(mod, "lookup").coroStates;
    YK_ASSERT_EQ(states.size(), 2u);
    YK_ASSERT_TRUE(std::ranges::find(states[0].dependencies, "effects") != states[0].dependencies.end());
    YK_ASSERT_TRUE(std::ranges::find(states[1].dependencies, "effects") == states[1].dependencies.end());
}

YK_TEST(suspend_imported_contract_uses_unified_artifacts) {
    // 仅调用普通函数的消费端保留依赖中的挂起契约，不产生恢复函数
    auto check = [](const std::string& declarations, bool hasSuspendDecl) {
        yk::DiagnosticEngine diag("app.yk");
        const std::string lib = "namespace lib\npublic fun ready(): Int = 9\n" + declarations;
        const std::string app = "import lib.ready\ninternal fun main(): Int = ready()\n";
        // 此处刻意隔离标准库，仅由 lib 的声明决定输入中是否有挂起契约
        auto hir = checkWithStd("app", "app.yk", {{"lib", "lib.yk", true, true, lib}, {"app", "app.yk", false, true, app}}, diag, {});
        if (diag.hasErrors())
            throw yk::test::TestFailure(diag.items().front().message);
        YK_ASSERT_EQ(hir.usesSuspend, hasSuspendDecl);
        auto mod = yk::Lowering().lower(hir);
        YK_ASSERT_TRUE(findBody(mod, "main").coroStates.empty());
        const auto bytes = yk::emitBytecode(mod, diag);
        YK_ASSERT_FALSE(diag.hasErrors());
        char error[512]{};
        auto* loaded = ykvm_load_module(bytes.data(), bytes.size(), error, sizeof(error));
        if (!loaded)
            throw yk::test::TestFailure(error);
        const auto major = loaded->format_major;
        const auto minor = loaded->format_minor;
        ykvm_free_module(loaded);
        YK_ASSERT_EQ(major, YK_YKB_FORMAT_MAJOR);
        YK_ASSERT_EQ(minor, YK_YKB_FORMAT_MINOR);
        const auto output = yk::emitC11(mod);
        YK_ASSERT_CONTAINS(output.cSource, "YK_AOT_IMAGE_DESC(YK_RUNTIME_ABI_VERSION)");
        YK_ASSERT_TRUE(output.cSource.find("ykc_resume_") == std::string::npos);
    };
    check("public fun fetch(): Int = 1\n", false);
    check("public suspend fun fetch(): Int = 1\n", true);
    check("public interface Handler { internal suspend fun fetch(): Int }\n", true);
    check("public fun handler(): suspend () -> Int = { 1 }\n", true);
    check("public suspend fun <T> echo(x: T): T = x\n", true);
}

YK_TEST(suspend_evaluated_argument_is_not_a_variable_alias) {
    auto mod = lowerScript(R"(
@Native("test.pause")
internal suspend fun pauseNow()

internal fun take(a: Int, b: Int): Int = a * 10 + b
internal fun increment(x: Int): Int = x + 1
internal fun plain(n: Int): Int {
    var x = 0
    while (x < n) { x = increment(x) }
    return x
}
internal suspend fun held(): Int {
    var x = 1
    defer { take(x, x) }
    return take(x, if (x == 1) {
        x = 3
        pauseNow()
        1
    } else 0)
}
)");
    const auto& plain = findBody(mod, "plain");
    bool checked = false;
    for (const auto& block : plain.blocks)
        for (const auto& inst : block.insts)
            if (inst.op == yk::LirOp::Call) {
                YK_ASSERT_EQ(plain.locals.at(inst.args.at(0)).name, std::string("x"));
                checked = true;
            }
    YK_ASSERT_TRUE(checked);
    const auto& held = findBody(mod, "held");
    YK_ASSERT_EQ(held.coroStates.size(), 1u);
    const auto& slots = held.coroStates[0].slots;
    YK_ASSERT_EQ(slots.size(), 2u);
    YK_ASSERT_TRUE(slots[0].local != slots[1].local);
    YK_ASSERT_TRUE(held.locals[slots[0].local].mutableBinding);
    YK_ASSERT_FALSE(held.locals[slots[1].local].mutableBinding);
}

YK_TEST(suspend_wire_capability_and_layout) {
    auto mod = lowerScript(R"(
@Native("test.sync")
internal fun syncNow()

@Native("test.pause")
internal suspend fun pauseNow()

@Native("test.pause")
internal suspend fun pauseAlias()

internal val labelPrefix = ">"
internal object Cache {
    internal val count = 1
}
public suspend fun readState(): Int {
    pauseNow()
    return labelPrefix.length + Cache.count
}

public suspend fun delay(n: Int, label: String): Int {
    pauseNow()
    return n + label.length
}

private suspend fun main(): Int = readState()
)");
    auto encode = [](const yk::LirModule& module) {
        yk::DiagnosticEngine diag("app.yk");
        auto data = yk::emitBytecode(module, diag);
        YK_ASSERT_TRUE(!diag.hasErrors() && data.size() > 8u);
        return data;
    };
    char error[512]{};
    auto rejects = [&](const std::vector<uint8_t>& bad, std::source_location where = std::source_location::current()) {
        auto* loaded = ykvm_load_module(bad.data(), bad.size(), error, sizeof(error));
        if (loaded) {
            ykvm_free_module(loaded);
            throw yk::test::TestFailure("malformed bytecode was accepted at line " + std::to_string(where.line()));
        }
    };
    auto data = encode(mod);
    auto* loaded = ykvm_load_module(data.data(), data.size(), error, sizeof(error));
    if (!loaded)
        throw yk::test::TestFailure(error);
    const auto id = findBody(mod, "delay").id;
    YK_ASSERT_EQ(loaded->format_major, YK_YKB_FORMAT_MAJOR);
    YK_ASSERT_EQ(loaded->format_minor, YK_YKB_FORMAT_MINOR);
    const auto* coro = loaded->funcs[id].coro;
    YK_ASSERT_TRUE(coro && coro->state_count == 1u);
    const auto nativeId = findBody(mod, "pauseNow").id;
    const auto& native = loaded->funcs[nativeId];
    YK_ASSERT_TRUE(native.is_native && native.coro && native.coro->state_count == 0u && loaded->natives[native.native_index].is_suspend);
    YK_ASSERT_EQ(std::string(loaded->natives[native.native_index].name), "test.pause");
    YK_ASSERT_EQ(loaded->funcs[findBody(mod, "pauseAlias").id].native_index, native.native_index);
    YK_ASSERT_TRUE(loaded->funcs[findBody(mod, "syncNow").id].native_index != native.native_index);
    const auto& state = coro->states[0];
    YK_ASSERT_EQ(state.desc.slot_count, 2u);
    YK_ASSERT_EQ(state.desc.read_count, 0u);
    const auto withReads = findBody(mod, "readState").id;
    const auto& reads = loaded->funcs[withReads].coro->states[0].desc;
    YK_ASSERT_EQ(reads.read_count, 2u);
    YK_ASSERT_TRUE(reads.reads[0].kind == YK_CORO_READ_GLOBAL && reads.reads[1].kind == YK_CORO_READ_SINGLETON);
    YK_ASSERT_TRUE(reads.reads[0].gc_type && reads.reads[1].gc_type);
    checkEntryReads(mod, *loaded);
    YK_ASSERT_TRUE(!state.desc.slots[0].value.gc_type && state.desc.slots[1].value.gc_type);
    YK_ASSERT_TRUE(yk_insn_op(loaded->funcs[id].insns[state.checkpoint_pc]) == YK_OP_CORO_CHECK);
    ykvm_free_module(loaded);

    ++data[6];
    rejects(data);
    YK_ASSERT_CONTAINS(std::string(error), "rebuild");
    data = encode(mod);
    data.pop_back();
    rejects(data);

    // 仅修改宿主或原生契约也必须在装载时拒绝
    auto mainExport = std::ranges::find(mod.hostExportFuncs, "main", &yk::HostExportFuncContract::shortName);
    YK_ASSERT_TRUE(mainExport != mod.hostExportFuncs.end() && mainExport->isSuspend);
    mainExport->isSuspend = false;
    rejects(encode(mod));
    YK_ASSERT_CONTAINS(std::string(error), "inconsistent main contract");
    mainExport->isSuspend = true;
    const auto mainIndex = mod.mainFuncIndex;
    mod.mainFuncIndex = static_cast<int32_t>(withReads);
    rejects(encode(mod));
    YK_ASSERT_CONTAINS(std::string(error), "invalid main entry");
    mod.mainFuncIndex = mainIndex;
    auto host = std::ranges::find(mod.hostExportFuncs, "delay", &yk::HostExportFuncContract::shortName);
    YK_ASSERT_TRUE(host != mod.hostExportFuncs.end() && host->isSuspend);
    host->isSuspend = false;
    rejects(encode(mod));
    YK_ASSERT_CONTAINS(std::string(error), "host export function contract");
    host->isSuspend = true;
    host->sigHash ^= 1u;
    rejects(encode(mod));
    YK_ASSERT_CONTAINS(std::string(error), "host export function contract");
    host->sigHash ^= 1u;
    auto req = std::ranges::find(mod.nativeRequirements, "test.pause", &yk::HostNativeReq::name);
    YK_ASSERT_TRUE(req != mod.nativeRequirements.end() && req->isSuspend);
    req->isSuspend = false;
    rejects(encode(mod));
    YK_ASSERT_CONTAINS(std::string(error), "native");
    req->isSuspend = true;
    req->isVal = true;
    rejects(encode(mod));
    YK_ASSERT_CONTAINS(std::string(error), "native requirement");
    req->isVal = false;
    req->paramTypeSigs.push_back("Int");
    rejects(encode(mod));
    YK_ASSERT_CONTAINS(std::string(error), "native descriptor");
    req->paramTypeSigs.clear();
    const auto ordinal = mod.functions[nativeId].nativeIndex;
    mod.functions[nativeId].nativeIndex = findBody(mod, "syncNow").nativeIndex;
    rejects(encode(mod));
    YK_ASSERT_CONTAINS(std::string(error), "native descriptor");
    mod.functions[nativeId].nativeIndex = UINT32_MAX;
    rejects(encode(mod));
    YK_ASSERT_CONTAINS(std::string(error), "native descriptor");
    mod.functions[nativeId].nativeIndex = ordinal;

    auto& readState = mod.functions[withReads].coroStates.front();
    auto validReads = readState.reads;
    // 模块入口表和恢复点各自接受结构校验
    auto& entry = mod.coroReads.at(withReads);
    const auto validEntry = entry;
    mod.coroReads.emplace(UINT32_MAX, validEntry);
    rejects(encode(mod));
    mod.coroReads.erase(UINT32_MAX);
    entry.clear();
    rejects(encode(mod));
    entry = {{UINT32_MAX, yk::LirCoroRead::Kind::Import}};
    rejects(encode(mod));
    entry = {{UINT32_MAX, yk::LirCoroRead::Kind::Module}};
    rejects(encode(mod));
    entry = {{UINT32_MAX, yk::LirCoroRead::Kind::Dispatch}};
    rejects(encode(mod));
    entry = {{validReads.front().index, yk::LirCoroRead::Kind::Dispatch, 0, YK_BASE_VTABLE_COUNT}};
    rejects(encode(mod));
    entry = {{0u, static_cast<yk::LirCoroRead::Kind>(UINT8_MAX)}};
    rejects(encode(mod));
    entry = validEntry;
    std::swap(entry.front(), entry.back());
    rejects(encode(mod));
    entry = validEntry;
    readState.reads[0].index = UINT32_MAX;
    rejects(encode(mod));
    readState.reads = validReads;
    readState.reads[1] = readState.reads[0];
    rejects(encode(mod));
    readState.reads = validReads;
    readState.reads[1].index = UINT32_MAX;
    rejects(encode(mod));
    readState.reads = validReads;
    auto& bad = mod.functions[id].coroStates.front();
    auto saved = bad;
    bad.payloadAlign = 3;
    rejects(encode(mod));
    bad = saved;
    bad.slots[1].offset = bad.slots[0].offset;
    rejects(encode(mod));
    bad = saved;
    bad.slots[0].local = UINT32_MAX;
    rejects(encode(mod));
    bad = saved;
    mod.functions[id].blocks[bad.block].term.coroState = 0;
    rejects(encode(mod));
}

YK_TEST(suspend_native_slots_checked_before_start_and_replacement) {
    auto mod = lowerScript(R"(
@Native("test.fetch")
internal suspend fun fetch(value: Int): String

public fun main(): Int = 42
)");
    yk::DiagnosticEngine diag("app.yk");
    auto encode = [&] {
        auto data = yk::emitBytecode(mod, diag);
        YK_ASSERT_TRUE(!diag.hasErrors() && data.size() > 8u);
        return data;
    };
    auto good = encode();
    auto& fn = mod.functions[findBody(mod, "fetch").id];
    std::vector<std::vector<uint8_t>> malformed;
    // 保留正确的宿主签名，只改变声明在字节码里实际使用的参数或返回槽
    for (auto type : {mod.types.longType(), mod.types.floatType()}) {
        fn.paramTypes[0] = type;
        malformed.push_back(encode());
    }
    fn.paramTypes[0] = mod.types.intType();
    for (auto type : {mod.types.intType(), mod.types.longType(), mod.types.anyRefType()}) {
        fn.returnType = type;
        malformed.push_back(encode());
    }

    yk_vm_install();
    yk::Space sp;
    const char* param = "Int";
    const YkHostFuncSig sig{0u, 1u, &param, "String"};
    auto fetch = [](YkSpace*, void*, YkSuspendCall*, void*, void*) { return YK_ERR_DENIED; };
    YK_ASSERT_EQ(yk_space_bind_suspend(sp.raw(), "test.fetch", fetch, nullptr, nullptr, &sig), YK_OK);
    YK_ASSERT_EQ(yk_space_load_module_file(sp.raw(), YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
    for (bool replace : {false, true}) {
        auto load = [&](const std::vector<uint8_t>& bytes) { return replace ? yk_space_hot_replace_module(sp.raw(), bytes.data(), bytes.size()) : yk_space_load_module(sp.raw(), bytes.data(), bytes.size(), nullptr, 0); };
        for (auto& bytes : malformed) {
            YK_ASSERT_EQ(load(bytes), YK_ERR_BAD_BYTECODE);
            YK_ASSERT_CONTAINS(yk_space_last_error(sp.raw()), "ABI mismatch");
        }
        YK_ASSERT_EQ(load(good), YK_OK);
        int32_t value = 0;
        YK_ASSERT_EQ(yk_space_call_main(sp.raw(), "app", &value), YK_OK);
        YK_ASSERT_EQ(value, 42);
    }
}

YK_TEST(suspend_call_signature_parameter_limits) {
    // 计数与挂起位各占一字节，保留指令可表示的完整实参数量
    std::string types;
    std::string args;
    for (unsigned count = 1u; count <= 256u; ++count) {
        types += count == 1u ? "Int" : ", Int";
        args += count == 1u ? "1" : ", 1";
        if (count < 255u)
            continue;
        auto mod = lowerScript("internal suspend fun consume(f: suspend (" + types + ") -> Int): Int = f(" + args + ")");
        yk::DiagnosticEngine diag("app.yk");
        const auto data = yk::emitBytecode(mod, diag);
        if (count == 256u) {
            YK_ASSERT_TRUE(data.empty() && diag.hasErrors());
            YK_ASSERT_CONTAINS(diag.items().front().message, "argument count exceeds 255");
            continue;
        }
        YK_ASSERT_FALSE(diag.hasErrors());
        char error[512]{};
        std::unique_ptr<YkVmModule, decltype(&ykvm_free_module)> loaded(ykvm_load_module(data.data(), data.size(), error, sizeof(error)), ykvm_free_module);
        if (!loaded)
            throw yk::test::TestFailure(error);
        bool matched = false;
        for (uint32_t i = 0; i < loaded->call_sig_count; ++i)
            matched |= loaded->call_sigs[i].is_suspend && loaded->call_sigs[i].param_count == count;
        YK_ASSERT_TRUE(matched);
    }
}

YK_TEST(suspend_call_contract_survives_wire_encoding) {
    auto mod = lowerScript(R"(
internal suspend fun now(): Int = 1
public suspend fun direct(): Int = now()
public suspend fun indirect(f: () -> Int, g: suspend () -> Int): Int = f() + g()
)");
    char error[512]{};
    auto load = [&]() {
        yk::DiagnosticEngine diag("app.yk");
        auto data = yk::emitBytecode(mod, diag);
        YK_ASSERT_TRUE(!diag.hasErrors() && !data.empty());
        return ykvm_load_module(data.data(), data.size(), error, sizeof(error));
    };
    auto* valid = load();
    if (!valid)
        throw yk::test::TestFailure(error);
    const auto& indirect = valid->funcs[findBody(mod, "indirect").id];
    std::vector<uint16_t> indices;
    for (unsigned pc = 0; pc < indirect.insn_count; ++pc)
        if (yk_insn_op(indirect.insns[pc]) == YK_OP_CALL_CLOSURE)
            indices.push_back(yk_insn_c(indirect.insns[pc]));
    YK_ASSERT_EQ(indices.size(), 2u);
    YK_ASSERT_TRUE(indices[0] != indices[1]);
    YK_ASSERT_FALSE(valid->call_sigs[indices[0]].is_suspend);
    YK_ASSERT_TRUE(valid->call_sigs[indices[1]].is_suspend);
    ykvm_free_module(valid);

    auto rejects = [&]() {
        auto* loaded = load();
        if (loaded)
            ykvm_free_module(loaded);
        YK_ASSERT_TRUE(!loaded && std::string(error).find("suspension point") != std::string::npos);
    };
    auto& fn = mod.functions[findBody(mod, "direct").id];
    const auto& call = fn.blocks[fn.coroStates.front().block].insts.back();
    // 尺寸和对齐均相同，仍不能换成不同的值类型
    fn.locals[call.dst].type = mod.types.floatType();
    rejects();
    fn.locals[call.dst].type = mod.types.intType();
    mod.functions[findBody(mod, "now").id].isSuspend = false;
    rejects();
}
