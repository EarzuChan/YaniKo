#include "lowering/lir.hpp"

#include <algorithm>
#include <bit>
#include <deque>
#include <set>
#include <stdexcept>
#include <unordered_set>

namespace yk {
namespace {

// 普通返回和取消是同一 CFG 的两条边。只在确有检查点的函数上求不动点
using Live = std::vector<uint64_t>;

void setLocal(Live& live, uint32_t id, bool used = true) {
    if (id == INVALID_LIR_ID)
        return;
    uint64_t mask = uint64_t{1} << (id % 64);
    auto& word = live.at(id / 64);
    word = used ? word | mask : word & ~mask;
}

void transfer(const LirInst& inst, Live& live) {
    visitLirLocals(inst, [&](uint32_t id, LocalAccess access) { setLocal(live, id, access != LocalAccess::Write); });
}

template <class F> void successors(const LirTerm& term, F visit) {
    switch (term.kind) {
    case LirTerm::Kind::Branch:
    case LirTerm::Kind::Suspend:
        visit(term.targetFalse);
        [[fallthrough]];
    case LirTerm::Kind::Jump:
        visit(term.targetTrue);
        break;
    default:
        break;
    }
}

Live liveOut(const LirBlock& bb, const std::vector<Live>& inputs) {
    Live live(inputs.front().size());
    successors(bb.term, [&](uint32_t next) {
        const Live& in = inputs.at(next);
        for (size_t i = 0; i < live.size(); ++i)
            live[i] |= in[i];
    });
    return live;
}

std::vector<Live> solveLiveness(const LirFunction& fn) {
    size_t n = fn.blocks.size();
    std::vector<Live> inputs(n, Live((fn.locals.size() + 63) / 64));
    std::vector<std::vector<uint32_t>> preds(n);
    std::vector<bool> queued(n, true);
    std::deque<uint32_t> work;
    for (const auto& bb : fn.blocks) {
        successors(bb.term, [&](uint32_t next) { preds.at(next).push_back(bb.id); });
        work.push_front(bb.id);
    }

    while (!work.empty()) {
        uint32_t id = work.front();
        work.pop_front();
        queued[id] = false;
        const auto& bb = fn.blocks[id];
        Live live = liveOut(bb, inputs);
        if (bb.term.kind == LirTerm::Kind::Branch || bb.term.hasReturnValue)
            setLocal(live, bb.term.valueLocal);
        for (auto it = bb.insts.rbegin(); it != bb.insts.rend(); ++it)
            transfer(*it, live);
        if (live == inputs[id])
            continue;
        inputs[id] = std::move(live);
        for (uint32_t prev : preds[id]) {
            if (!queued[prev]) {
                queued[prev] = true;
                work.push_back(prev);
            }
        }
    }
    return inputs;
}

// 使用值布局，引用只存指针。堆对象对齐与值本身的对齐是两个不同概念
struct Layout {
    uint64_t size = 0;
    uint32_t alignment = 1;

    uint32_t add(uint32_t bytes, uint32_t align) {
        if (!std::has_single_bit(align))
            throw std::logic_error("invalid coroutine value alignment");
        alignment = std::max(alignment, align);
        uint64_t offset = (size + align - 1) & ~(uint64_t{align} - 1);
        size = offset + bytes;
        if (size > UINT32_MAX)
            throw std::overflow_error("coroutine layout exceeds 32-bit limit");
        return static_cast<uint32_t>(offset);
    }
};

// 每个恢复点从两条出边开始，穿过普通本地调用、闭包创建及单例初始化
// 依赖追踪和存活分析共用 CFG，清理体与写回无需按源码形状另行推断
class ExecutionDependencies {
public:
    explicit ExecutionDependencies(const LirModule& mod) : m_mod(mod) {}

    std::vector<std::string> collect(const LirFunction& fn, const LirCoroState& state) {
        const auto& site = fn.blocks.at(state.block);
        type(fn.returnType);
        type(site.insts.back().type);
        for (const auto& slot : state.slots)
            type(fn.locals.at(slot.local).type);
        successors(site.term, [&](uint32_t id) { block(fn, id); });
        while (!m_blocks.empty()) {
            auto [func, id] = m_blocks.back();
            m_blocks.pop_back();
            const auto& bb = func->blocks.at(id);
            module(func->declarationModule);
            for (const auto& owner : bb.embeddedModules)
                module(owner);
            for (const auto& inst : bb.insts) {
                type(inst.type);
                type(inst.srcType);
                visitLirLocals(inst, [&](uint32_t id, LocalAccess) { type(func->locals.at(id).type); });
                switch (inst.op) {
                case LirOp::CallImport:
                    module(m_mod.imports.at(inst.targetId).moduleName);
                    break;
                case LirOp::Call:
                case LirOp::ClosureNew:
                    function(inst.targetId);
                    break;
                case LirOp::GetSingleton:
                    function(m_mod.singletons.at(inst.targetId).initFuncId);
                    break;
                case LirOp::VCall:
                    dispatch(inst.immU64, inst.targetId);
                    break;
                case LirOp::AnyToString:
                case LirOp::AnyHash:
                case LirOp::AnyEq:
                    dispatch(0, INVALID_LIR_ID);
                    break;
                default:
                    break;
                }
            }
            successors(bb.term, [&](uint32_t next) { block(*func, next); });
        }
        return {m_modules.begin(), m_modules.end()};
    }

private:
    void module(const std::string& name) {
        if (!name.empty() && name != m_mod.moduleName)
            m_modules.insert(name);
    }

    void block(const LirFunction& fn, uint32_t id) {
        if (m_visited.insert((uint64_t{fn.id} << 32) | id).second)
            m_blocks.emplace_back(&fn, id);
    }

    void function(uint32_t id) {
        if (id == INVALID_LIR_ID)
            return;
        const auto& fn = m_mod.functions.at(id);
        module(fn.declarationModule);
        if (!fn.isImported && !fn.blocks.empty())
            block(fn, 0);
    }

    void type(TypeId id) {
        if (id == INVALID_TYPE_ID || !m_types.insert(id).second)
            return;
        module(m_mod.typeMigrationMetas.at(id).declModule);
        const auto& info = m_mod.types.get(id);
        type(info.elemType);
        type(info.funcReturnType);
        for (auto arg : info.funcParamTypes)
            type(arg);
        for (auto arg : info.genericDisplayArgs)
            type(arg);
        for (auto iface : info.implementedInterfaces)
            type(iface);
        for (const auto& field : info.fields)
            type(field.type);
        for (const auto& variant : info.enumVariants)
            for (const auto& field : variant.fields)
                type(field.type);
    }

    // 静态可达的分派槽也可能经本地实现转调外部模块，具体接收者在空间安全点补充核对
    void dispatch(uint64_t iface, uint32_t slot) {
        if (!m_dispatch.emplace(iface, slot).second)
            return;
        for (TypeId id = 0; id < m_mod.typeMigrationMetas.size(); ++id) {
            const auto& info = m_mod.types.get(id);
            if (iface == 0 && info.hasBaseVTable) {
                for (auto target : info.baseVTable)
                    function(target);
            }
            for (const auto& table : info.itable)
                if (table.ifaceTypeHash == iface && slot < table.methodFuncIds.size())
                    function(table.methodFuncIds[slot]);
        }
    }

    const LirModule& m_mod;
    std::set<std::string> m_modules;
    std::set<std::pair<uint64_t, uint32_t>> m_dispatch;
    std::unordered_set<uint64_t> m_visited;
    std::unordered_set<TypeId> m_types;
    std::vector<std::pair<const LirFunction*, uint32_t>> m_blocks;
};

void planStates(const LirModule& mod, LirFunction& fn) {
    const auto& types = mod.types;
    auto inputs = solveLiveness(fn);
    for (auto& state : fn.coroStates) {
        const auto& bb = fn.blocks.at(state.block);
        const auto& call = bb.insts.back();
        Live live = liveOut(bb, inputs);
        // 结果由被等待方写入独立槽，挂起时还未定义，取消边也不可读取
        setLocal(live, call.dst, false);
        Layout layout;
        for (size_t i = 0; i < live.size(); ++i) {
            for (uint64_t word = live[i]; word; word &= word - 1) {
                uint32_t id = static_cast<uint32_t>(i * 64 + std::countr_zero(word));
                const auto& local = fn.locals.at(id);
                if (local.isMutatingThis)
                    throw std::logic_error("borrowed mutating receiver cannot cross suspension");
                if (local.type == types.unitType())
                    continue;
                const auto& value = types.get(local.type);
                state.slots.push_back({id, layout.add(value.size, value.align)});
            }
        }
        if (call.dst != INVALID_LIR_ID) {
            const auto& result = types.get(fn.locals.at(call.dst).type);
            state.resultOffset = layout.add(result.size, result.align);
        } else {
            state.resultOffset = static_cast<uint32_t>(layout.size);
        }
        state.payloadSize = static_cast<uint32_t>(layout.size);
        state.payloadAlign = layout.alignment;
        state.dependencies = ExecutionDependencies(mod).collect(fn, state);
    }
}

} // namespace

void finalizeCoroutineStates(LirModule& mod) {
    for (auto& fn : mod.functions) {
        if (!fn.isSuspend || fn.isImported)
            continue;
        if (fn.isCoroEntry) {
            Layout args;
            for (auto id : fn.paramTypes) {
                const auto& value = mod.types.get(id);
                args.add(std::max(1u, value.size), value.align);
            }
            fn.coroArgsSize = args.add(0u, args.alignment);
        }
        if (!fn.coroStates.empty())
            planStates(mod, fn);
    }
}

} // namespace yk
