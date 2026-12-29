#include "lowering/lir.hpp"
#include "yaniko/aot.h"

#include <algorithm>
#include <bit>
#include <deque>
#include <iterator>
#include <optional>
#include <set>
#include <stdexcept>
#include <unordered_map>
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

using ReadKind = LirCoroRead::Kind;
using ReadKey = LirCoroRead;
using DispatchKey = std::pair<uint64_t, uint32_t>;

std::optional<DispatchKey> virtualSlot(const LirInst& inst) {
    switch (inst.op) {
    case LirOp::VCall:
        return DispatchKey{inst.immU64, inst.targetId};
    case LirOp::AnyToString:
        return DispatchKey{0, YK_BASE_VSLOT_TO_STRING};
    case LirOp::AnyHash:
        return DispatchKey{0, YK_BASE_VSLOT_HASH_CODE};
    case LirOp::AnyEq:
        return DispatchKey{0, YK_BASE_VSLOT_EQUALS};
    default:
        return std::nullopt;
    }
}

// 虚分派实现本身也是可跨模块调用的入口。建立一次索引，普通入口摘要与各恢复点共用
class DispatchTargets {
public:
    explicit DispatchTargets(const LirModule& mod) : m_mod(mod) {}

    const std::vector<uint32_t>& lookup(DispatchKey key) {
        index();
        return m_targets[key];
    }

    bool isEntry(uint32_t id) {
        const auto& fn = m_mod.functions[id];
        return fn.isClosureEntry || (fn.isExported && !fn.isImported && !fn.isInit) || inTable(id);
    }

    bool inTable(uint32_t id) {
        index();
        return m_entries[id];
    }

    // 全局 val 只用作一次分派的接收者时，安全点可以只查询该方法
    // 存入其他位置、用作实参、跨块或无法唯一追踪的情形仍检查整个对象
    ReadKey receiver(const LirFunction& fn, const LirBlock& block, const LirInst& load) {
        auto [it, inserted] = m_uses.try_emplace(fn.id);
        auto& uses = it->second;
        if (inserted) {
            uses.resize(fn.locals.size());
            for (const auto& bb : fn.blocks) {
                for (const auto& inst : bb.insts)
                    visitLirLocals(inst, [&](uint32_t id, LocalAccess access) {
                        auto& use = uses.at(id);
                        if (access == LocalAccess::Write) {
                            use.escapes |= use.defined;
                            use.defined = true;
                        } else {
                            use.escapes |= access == LocalAccess::Update || (use.inst && use.inst != &inst);
                            use.block = &bb;
                            use.inst = &inst;
                        }
                    });
                if (bb.term.valueLocal != INVALID_LIR_ID)
                    uses.at(bb.term.valueLocal).escapes = true;
            }
        }
        for (const auto* producer = &load; producer->dst != INVALID_LIR_ID;) {
            const auto& use = uses.at(producer->dst);
            if (use.escapes || use.block != &block || use.inst <= producer || use.inst->lhs != producer->dst)
                break;
            const auto& next = *use.inst;
            if (next.op == LirOp::Copy) {
                producer = &next;
                continue;
            }
            auto slot = virtualSlot(next);
            if (!slot || slot->second > UINT16_MAX || next.rhs == producer->dst)
                break;
            // VCall 的首个参数和 lhs 都记录接收者，其余参数不能再次传出它
            if (next.args.size() > 1 && std::find(next.args.begin() + 1, next.args.end(), producer->dst) != next.args.end())
                break;
            return {load.targetId, ReadKind::Dispatch, slot->first, static_cast<uint16_t>(slot->second)};
        }
        return {load.targetId, ReadKind::Global};
    }

private:
    struct Use {
        const LirBlock* block = nullptr;
        const LirInst* inst = nullptr;
        bool escapes = false;
        bool defined = false;
    };

    void index() {
        if (!m_entries.empty())
            return;
        m_entries.resize(m_mod.functions.size());
        for (const auto& singleton : m_mod.singletons)
            if (singleton.initFuncId != INVALID_LIR_ID)
                m_entries.at(singleton.initFuncId) = true;
        for (const auto& info : m_mod.types.allTypes()) {
            if (info.kind != TypeKind::Class)
                continue;
            if (info.hasBaseVTable)
                for (uint32_t i = 0; i < std::size(info.baseVTable); ++i)
                    add({0, i}, info.baseVTable[i]);
            for (const auto& table : info.itable)
                for (uint32_t i = 0; i < table.methodFuncIds.size(); ++i)
                    add({table.ifaceTypeHash, i}, table.methodFuncIds[i]);
        }
    }

    void add(DispatchKey key, uint32_t id) {
        if (id != INVALID_LIR_ID) {
            m_entries.at(id) = true;
            m_targets[key].push_back(id);
        }
    }

    const LirModule& m_mod;
    std::map<DispatchKey, std::vector<uint32_t>> m_targets;
    std::unordered_map<uint32_t, std::vector<Use>> m_uses;
    std::vector<bool> m_entries;
};

// 同块内从全局 val 取出的引用及其副本由安全点沿实际对象分派
// 跨块、重赋值和恢复后新建的接收者仍须覆盖可能的实现。块序号避免逐块清空局部表
class BlockReceivers {
public:
    void beginBlock() {
        ++m_block;
    }

    bool fromVal(uint32_t local) const {
        return local < m_sources.size() && m_sources[local] == m_block;
    }

    void define(uint32_t local, bool stable) {
        if (local == INVALID_LIR_ID)
            return;
        if (stable && local >= m_sources.size())
            m_sources.resize(local + 1);
        if (local < m_sources.size())
            m_sources[local] = stable ? m_block : 0;
    }

private:
    size_t m_block = 0;
    std::vector<size_t> m_sources;
};

template <class Visit> void visitMethods(const TypeInfo& info, Visit visit) {
    if (info.hasBaseVTable)
        for (uint32_t id : info.baseVTable)
            if (id != INVALID_LIR_ID)
                visit(id);
    for (const auto& table : info.itable)
        for (uint32_t id : table.methodFuncIds)
            if (id != INVALID_LIR_ID)
                visit(id);
}

template <class Read, class Call, class Dispatch>
void visitExecution(const LirModule& mod, const LirFunction& fn, const LirBlock& bb, const LirInst& inst, DispatchTargets& targets, BlockReceivers& receivers, Read read, Call call, Dispatch dispatch) {
    bool stable = false;
    switch (inst.op) {
    case LirOp::CallImport:
        read(ReadKey{inst.targetId, ReadKind::Import});
        break;
    case LirOp::Call:
    case LirOp::ClosureNew:
        call(inst.targetId);
        break;
    case LirOp::Copy:
        stable = receivers.fromVal(inst.lhs);
        break;
    case LirOp::LoadGlobal: {
        const auto& global = mod.globals.at(inst.targetId);
        if (mod.types.hasReferences(global.type)) {
            stable = global.isVal && mod.types.isReference(global.type);
            read(stable ? targets.receiver(fn, bb, inst) : ReadKey{inst.targetId, ReadKind::Global});
        }
        break;
    }
    case LirOp::GetSingleton:
        read(ReadKey{inst.targetId, ReadKind::Singleton});
        break;
    case LirOp::ClassAlloc: {
        // 外部工厂可以只暴露接口。新实例尚不存在，调用方也看不到其私有实现
        visitMethods(mod.types.get(inst.type), call);
        break;
    }
    default:
        if (auto slot = virtualSlot(inst); slot && !receivers.fromVal(inst.lhs))
            dispatch(*slot);
        break;
    }
    receivers.define(inst.dst, stable);
}

template <class Visit> void visitNestedTypes(const TypeInfo& info, Visit visit) {
    visit(info.elemType);
    visit(info.funcReturnType);
    for (auto arg : info.funcParamTypes)
        visit(arg);
    for (auto arg : info.genericDisplayArgs)
        visit(arg);
    for (auto iface : info.implementedInterfaces)
        visit(iface);
    for (const auto& field : info.fields)
        visit(field.type);
    for (const auto& variant : info.enumVariants)
        for (const auto& field : variant.fields)
            visit(field.type);
}

template <class Visit> void visitExecutionTypes(const LirFunction& fn, const LirInst& inst, Visit visit) {
    visit(inst.type);
    visit(inst.srcType);
    visitLirLocals(inst, [&](uint32_t id, LocalAccess) { visit(fn.locals.at(id).type); });
}

// 分派实现的首参是 this。转交、捕获、作为结果或经副本再传出后，外部模块可能回调同一对象的其他方法
bool mayForwardReceiver(const LirInst& inst) {
    switch (inst.op) {
    case LirOp::ObjGuard:
    case LirOp::ClassFieldGet:
    case LirOp::RefEq:
    case LirOp::RefNe:
    case LirOp::IsInstance:
    case LirOp::DefaultToString:
    case LirOp::ObjIdentityHash:
    case LirOp::OwnerContext:
        return false;
    case LirOp::ClassFieldSet:
        return inst.rhs == 0;
    default:
        return inst.lhs == 0 || inst.rhs == 0 || std::ranges::find(inst.args, 0u) != inst.args.end();
    }
}

// 从实际入口出发，每个函数只扫描一次可达块。类型和虚槽共用反向调用图
void collectEntryReads(LirModule& mod, DispatchTargets& targets) {
    const bool layouts = !mod.requiredDepModules.empty();
    if (!layouts && mod.imports.empty() && mod.singletons.empty() && std::ranges::none_of(mod.globals, [&](const auto& g) { return mod.types.hasReferences(g.type); }))
        return;
    std::vector<uint32_t> functions;
    std::vector<bool> queued(mod.functions.size());
    auto enqueue = [&](uint32_t id) {
        if (!queued.at(id)) {
            queued[id] = true;
            functions.push_back(id);
        }
    };
    for (const auto& fn : mod.functions)
        if (!fn.isInit && !fn.isImported && targets.isEntry(fn.id))
            enqueue(fn.id);
    if (functions.empty())
        return;
    std::vector<std::vector<size_t>> callers(mod.functions.size() + (layouts ? mod.types.allTypes().size() : 0));
    std::map<DispatchKey, size_t> slots;
    std::map<ReadKey, std::vector<size_t>> readers;
    std::unordered_map<std::string_view, uint32_t> moduleIds;
    for (uint32_t i = 0; i < mod.requiredDepModules.size(); ++i)
        moduleIds.emplace(mod.requiredDepModules[i], i);
    auto module = [&](const std::string& name, size_t owner) {
        if (name.empty() || name == mod.moduleName)
            return;
        auto it = moduleIds.find(name);
        if (it == moduleIds.end())
            throw std::logic_error("missing dependency for coroutine entry in module '" + name + "'");
        readers[{it->second, ReadKind::Module}].push_back(owner);
    };
    std::vector<TypeId> types;
    auto type = [&](TypeId id, size_t owner) {
        if (id == INVALID_TYPE_ID || mod.types.get(id).kind <= TypeKind::NativeHandle)
            return;
        auto& users = callers[mod.functions.size() + id];
        if (users.empty())
            types.push_back(id);
        if (users.empty() || users.back() != owner)
            users.push_back(owner);
    };
    std::vector<uint32_t> blocks;
    std::vector<bool> seen;
    BlockReceivers receivers;
    while (!functions.empty()) {
        const auto& fn = mod.functions[functions.back()];
        functions.pop_back();
        auto useType = [&](TypeId id) { type(id, fn.id); };
        if (layouts) {
            module(fn.declarationModule, fn.id);
            useType(fn.returnType);
            for (auto arg : fn.paramTypes)
                useType(arg);
        }
        if (fn.blocks.empty())
            continue;
        const bool checkReceiver = !fn.paramTypes.empty() && targets.inTable(fn.id);
        bool forwards = false;
        auto read = [&](ReadKey key) { readers[key].push_back(fn.id); };
        auto call = [&](uint32_t id) {
            if (id != INVALID_LIR_ID) {
                enqueue(id);
                callers.at(id).push_back(fn.id);
            }
        };
        auto dispatch = [&](DispatchKey key) {
            // 同一个虚槽只需连接一次所有可能的实现
            auto [it, inserted] = slots.try_emplace(key, callers.size());
            if (inserted) {
                callers.emplace_back();
                for (uint32_t id : targets.lookup(key)) {
                    enqueue(id);
                    callers.at(id).push_back(it->second);
                }
            }
            callers[it->second].push_back(fn.id);
        };
        seen.assign(fn.blocks.size(), false);
        blocks.push_back(0);
        while (!blocks.empty()) {
            auto id = blocks.back();
            blocks.pop_back();
            if (seen.at(id))
                continue;
            seen[id] = true;
            const auto& bb = fn.blocks[id];
            for (const auto& name : bb.embeddedModules)
                module(name, fn.id);
            receivers.beginBlock();
            forwards |= checkReceiver && bb.term.valueLocal == 0;
            for (const auto& inst : bb.insts) {
                if (checkReceiver && !forwards)
                    forwards = mayForwardReceiver(inst);
                if (layouts)
                    visitExecutionTypes(fn, inst, useType);
                visitExecution(mod, fn, bb, inst, targets, receivers, read, call, dispatch);
            }
            successors(bb.term, [&](uint32_t next) { blocks.push_back(next); });
        }
        // 同一转发入口可能服务于多个实现类，保留结论给安全点按实际对象查表
        mod.functions[fn.id].keepsReceiverLocal = checkReceiver && !forwards;
    }
    // 每个实际使用的复合类型只展开一次，递归字段通过已有节点闭环
    while (!types.empty()) {
        const TypeId id = types.back();
        types.pop_back();
        const size_t node = mod.functions.size() + id;
        module(mod.typeMigrationMetas.at(id).declModule, node);
        visitNestedTypes(mod.types.get(id), [&](TypeId child) { type(child, node); });
    }
    // 按种类和编号处理种子，直接得到稳定、无重复的稀疏摘要
    std::vector<const ReadKey*> last(callers.size(), nullptr);
    for (auto& [key, work] : readers) {
        while (!work.empty()) {
            auto id = work.back();
            work.pop_back();
            if (last[id] == &key)
                continue;
            last[id] = &key;
            if (id < mod.functions.size() && targets.isEntry(static_cast<uint32_t>(id)))
                mod.coroReads[static_cast<uint32_t>(id)].push_back(key);
            work.insert(work.end(), callers[id].begin(), callers[id].end());
        }
    }
}

// 每个恢复点从两条出边开始，穿过普通本地调用、闭包创建及单例初始化
// 依赖追踪和存活分析共用 CFG，清理体与写回无需按源码形状另行推断
class ExecutionDependencies {
public:
    ExecutionDependencies(const LirModule& mod, DispatchTargets& targets) : m_mod(mod), m_targets(targets) {}

    void collect(const LirFunction& fn, LirCoroState& state) {
        const auto& site = fn.blocks.at(state.block);
        type(fn.returnType);
        type(site.insts.back().type);
        for (const auto& slot : state.slots)
            type(fn.locals.at(slot.local).type);
        auto read = [&](ReadKey key) {
            m_reads.insert(key);
            if (key.kind == ReadKind::Import)
                module(m_mod.imports.at(key.index).moduleName);
        };
        auto dispatch = [&](DispatchKey key) {
            if (m_dispatch.insert(key).second)
                for (uint32_t id : m_targets.lookup(key))
                    function(id);
        };
        successors(site.term, [&](uint32_t id) { block(fn, id); });
        BlockReceivers receivers;
        while (!m_blocks.empty()) {
            auto [func, id] = m_blocks.back();
            m_blocks.pop_back();
            const auto& bb = func->blocks.at(id);
            module(func->declarationModule);
            for (const auto& owner : bb.embeddedModules)
                module(owner);
            receivers.beginBlock();
            for (const auto& inst : bb.insts) {
                visitExecutionTypes(*func, inst, [&](TypeId id) { type(id); });
                visitExecution(m_mod, *func, bb, inst, m_targets, receivers, read, [&](uint32_t target) { function(target); }, dispatch);
            }
            successors(bb.term, [&](uint32_t next) { block(*func, next); });
        }
        state.dependencies.assign(m_modules.begin(), m_modules.end());
        // 后续读取的是安全点当时的模块状态，不能把挂起前的值拍进续体
        state.reads.assign(m_reads.begin(), m_reads.end());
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
        visitNestedTypes(m_mod.types.get(id), [&](TypeId child) { type(child); });
    }

    const LirModule& m_mod;
    DispatchTargets& m_targets;
    std::set<std::string> m_modules;
    std::set<ReadKey> m_reads;
    std::set<DispatchKey> m_dispatch;
    std::unordered_set<uint64_t> m_visited;
    std::unordered_set<TypeId> m_types;
    std::vector<std::pair<const LirFunction*, uint32_t>> m_blocks;
};

void planStates(const LirModule& mod, LirFunction& fn, DispatchTargets& targets) {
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
        ExecutionDependencies(mod, targets).collect(fn, state);
    }
}

} // namespace

void finalizeCoroutineStates(LirModule& mod) {
    DispatchTargets targets(mod);
    collectEntryReads(mod, targets);
    for (auto& fn : mod.functions) {
        if (!fn.isSuspend || fn.isImported)
            continue;
        if (!fn.coroStates.empty())
            planStates(mod, fn, targets);
    }
}

} // namespace yk
