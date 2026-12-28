#include "module_support.hpp"
#include "backend/c11_emitter.hpp"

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

} // namespace

YK_TEST(suspend_lir_liveness_and_registration) {
    const auto mod = lowerScript(R"(
@Align(64)
public struct Cell(val text: String, val n: Int)
var trace = 0

suspend fun leaf(n: Int): Cell {
    __yk_proto_yield()
    return Cell("answer", n)
}

public suspend fun run(a: String, dead: String, c: Cell): Int {
    trace = dead.length
    __yk_proto_yield()
    defer { trace = a.length }
    val b = leaf(c.n)
    __yk_proto_yield()
    return c.n + b.n
}
)");
    YK_ASSERT_TRUE(mod.usesSuspend);
    const auto& fn = findBody(mod, "run");
    YK_ASSERT_TRUE(fn.isCoroEntry);
    YK_ASSERT_FALSE(findBody(mod, "leaf").isCoroEntry);
    YK_ASSERT_EQ(fn.coroStates.size(), 3u);
    const auto& first = fn.coroStates.front();
    const auto& middle = fn.coroStates[1];
    const auto& last = fn.coroStates.back();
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
struct Box(var n: Int) {
    inline mutating fun change(block: () -> Unit) {
        n += 1
        block()
    }
}
suspend fun simple(): Int = 7
suspend fun run(): Int {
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
struct Count(var n: Int) {
    inline mutating fun shift(x: Int, block: () -> Unit) {
        n += x
        block()
    }
}
suspend fun argument(): Int {
    __yk_proto_yield()
    return 1
}
suspend fun update(): Int {
    val items = arrayOf(Count(7))
    items[argument() - 1].shift(argument()) { __yk_proto_yield() }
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
struct Count(var value: Int) {
    inline mutating suspend fun advance() {
        __yk_proto_yield()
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

YK_TEST(suspend_lir_sync_compatibility) {
    auto mod = lowerScript("fun ordinary(v: Int): Int = v + 1");
    YK_ASSERT_FALSE(mod.usesSuspend);
    for (const auto& fn : mod.functions)
        YK_ASSERT_TRUE(!fn.isSuspend && !fn.isCoroEntry && fn.coroStates.empty());
}

YK_TEST(suspend_imported_contract_isolates_consumer) {
    // 消费端仅调用普通函数，声明表仍包含依赖的其他契约。即使泛型模板没有实例也要隔离
    auto check = [](const std::string& declarations, bool experimental) {
        yk::DiagnosticEngine diag("app.yk");
        const std::string lib = "namespace lib\npublic fun ready(): Int = 9\n" + declarations;
        const std::string app = "import lib.ready\nfun main(): Int = ready()\n";
        auto hir = checkWithStd("app", "app.yk", {{"lib", "lib.yk", true, true, lib}, {"app", "app.yk", false, true, app}}, diag);
        if (diag.hasErrors())
            throw yk::test::TestFailure(diag.items().front().message);
        YK_ASSERT_EQ(hir.usesSuspend, experimental);
        auto mod = yk::Lowering().lower(hir);
        YK_ASSERT_EQ(mod.usesSuspend, experimental);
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
        YK_ASSERT_EQ(major, experimental ? YK_CORO_YKB_MAJOR : YK_YKB_FORMAT_MAJOR);
        YK_ASSERT_EQ(minor, experimental ? YK_CORO_YKB_MINOR : YK_YKB_FORMAT_MINOR);
        const auto output = yk::emitC11(mod);
        YK_ASSERT_EQ(output.cSource.find("YK_CORO_ABI_VERSION") != std::string::npos, experimental);
    };
    check("public fun fetch(): Int = 1\n", false);
    check("public suspend fun fetch(): Int = 1\n", true);
    check("public interface Handler { suspend fun fetch(): Int }\n", true);
    check("public fun handler(): suspend () -> Int = { 1 }\n", true);
    check("public suspend fun <T> echo(x: T): T = x\n", true);
}

YK_TEST(suspend_evaluated_argument_is_not_a_variable_alias) {
    auto mod = lowerScript(R"(
fun take(a: Int, b: Int): Int = a * 10 + b
fun increment(x: Int): Int = x + 1
fun plain(n: Int): Int {
    var x = 0
    while (x < n) { x = increment(x) }
    return x
}
suspend fun held(): Int {
    var x = 1
    defer { take(x, x) }
    return take(x, if (x == 1) {
        x = 3
        __yk_proto_yield()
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
public suspend fun delay(n: Int, label: String): Int {
    __yk_proto_yield()
    return n + label.length
}
)");
    auto encode = [](const yk::LirModule& module) {
        yk::DiagnosticEngine diag("app.yk");
        auto data = yk::emitBytecode(module, diag);
        YK_ASSERT_TRUE(!diag.hasErrors() && data.size() > 8u);
        return data;
    };
    char error[512]{};
    auto rejects = [&](const std::vector<uint8_t>& bad) {
        auto* loaded = ykvm_load_module(bad.data(), bad.size(), error, sizeof(error));
        if (loaded)
            ykvm_free_module(loaded);
        YK_ASSERT_TRUE(!loaded);
    };
    auto data = encode(mod);
    auto* loaded = ykvm_load_module(data.data(), data.size(), error, sizeof(error));
    if (!loaded)
        throw yk::test::TestFailure(error);
    const auto id = findBody(mod, "delay").id;
    YK_ASSERT_EQ(loaded->format_major, YK_CORO_YKB_MAJOR);
    YK_ASSERT_EQ(loaded->format_minor, YK_CORO_YKB_MINOR);
    const auto* coro = loaded->funcs[id].coro;
    YK_ASSERT_TRUE(coro && coro->entry.name && coro->state_count == 1u);
    const auto& state = coro->states[0];
    YK_ASSERT_EQ(state.desc.slot_count, 2u);
    YK_ASSERT_TRUE(!state.desc.slots[0].value.gc_type && state.desc.slots[1].value.gc_type);
    YK_ASSERT_TRUE(yk_insn_op(loaded->funcs[id].insns[state.checkpoint_pc]) == YK_OP_CORO_CHECK);
    ykvm_free_module(loaded);

    auto other = encode(lowerScript("fun sync(): Int = 0"));
    std::swap_ranges(data.begin() + 4, data.begin() + 8, other.begin() + 4);
    rejects(data);
    rejects(other);
    // 实验版本低于当前修订也必须拒绝，旧版可能把共享泛型中的挂起函数按 AnyRef 连接
    data = encode(mod);
    --data[6];
    rejects(data);
    YK_ASSERT_TRUE(std::string(error).find("experimental bytecode revision") != std::string::npos);
    data = encode(mod);
    data.pop_back();
    rejects(data);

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

YK_TEST(suspend_call_contract_survives_wire_encoding) {
    auto mod = lowerScript(R"(
suspend fun now(): Int = 1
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
