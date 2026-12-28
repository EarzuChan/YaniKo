#include "core/concrete.h"
#include "core/space_internal.h"
#ifndef YK_M6EX2_AOT_ONLY
#include "vm/vm_internal.h"
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace yk {
namespace {

using Clock = std::chrono::steady_clock;

void require(bool ok, YkSpace* space, const char* what, int line) {
    if (!ok) {
        std::fprintf(stderr, "driver.cpp:%d failed %s (%s)\n", line, what, space ? yk_space_last_error(space) : "no space");
        std::exit(1);
    }
}

#define CHECK(expr) require((expr), space, #expr, __LINE__)

double measureNs(auto operation) {
    const auto start = Clock::now();
    operation();
    return std::chrono::duration<double, std::nano>(Clock::now() - start).count();
}

double medianNs(auto operation) {
    operation();
    std::array<double, 7> times;
    for (auto& time : times)
        time = measureNs(operation);
    std::sort(times.begin(), times.end());
    return times[times.size() / 2];
}

double load(YkSpace* space, const std::string& dir, const char* module, bool vm) {
    const std::string path = dir + "/" + module + (vm ? ".ykb" : ".ykn");
    return measureNs([&] { CHECK(yk_space_load_module_file(space, path.c_str(), nullptr, 0) == YK_OK); }) / 1000;
}

YkFuncHandle* bind(YkSpace* space, const char* module, const char* name, std::initializer_list<const char*> args, const char* result) {
    const YkHostFuncSig sig{0, static_cast<uint32_t>(args.size()), args.begin(), result};
    YkFuncHandle* handle = nullptr;
    CHECK(yk_space_resolve_func(space, module, name, &sig, &handle) == YK_OK);
    return handle;
}

int32_t callInt(YkSpace* space, YkFuncHandle* fn, void* arg = nullptr) {
    int32_t result = -1;
    CHECK(yk_func_handle_call(space, fn, arg, &result) == YK_OK);
    return result;
}

void* makeList(YkSpace* space, YkFuncHandle* make, int32_t id) {
    void* list = nullptr;
    CHECK(yk_func_handle_call(space, make, &id, &list) == YK_OK && list);
    return list;
}

const YkTypeDesc* physical(void* list) {
    return ykrt_obj_type_desc(static_cast<const YkObjHeader*>(list));
}

const void* identity(void* list) {
    return ykrt_concrete_identity(list);
}

size_t concreteBytes(const YkConcreteStats& s) {
    return s.node_bytes + s.name_bytes + s.binding_bytes + s.table_bytes;
}

void report(YkSpace* space, const char* phase, int objects, int types, double gcNs = 0) {
    const auto s = ykrt_concrete_stats(space);
    YkGcStats g{};
    yk_gc_stats(space, &g);
    uint32_t active, retiredAot, retiredVm;
    ykrt_space_debug_version_stats(space, &active, &retiredAot, &retiredVm);
    std::printf("%s objects=%d types=%d live=%zu liveBytes=%zu gcUs=%.2f nodes=%zu nodeBytes=%zu nameBytes=%zu bindings=%zu bindingBytes=%zu tableBytes=%zu totalConcrete=%zu "
                "reps=%zu repTable=%zu repNames=%zu retiredVm=%u retiredAot=%u\n",
                phase, objects, types, g.live_objects, g.live_bytes, gcNs / 1000, s.node_count, s.node_bytes, s.name_bytes, s.binding_count, s.binding_bytes, s.table_bytes, concreteBytes(s), s.rep_count, s.rep_table_bytes, s.rep_name_bytes,
                retiredVm, retiredAot);
}

// 同一产物分批扩大实际使用的实参集合，各批先清空宿主根，计时只含稳定存活集上的完整收集
size_t growth(YkSpace* space, YkFuncHandle* make, int objects, int types) {
    std::vector<void*> roots(objects);
    std::vector<const void*> ids(types);
    for (int i = 0; i < objects; ++i) {
        const int index = i % types;
        roots[i] = makeList(space, make, index);
        CHECK(yk_root_add(space, roots[i]) == YK_OK);
        CHECK(physical(roots[i]) == physical(roots[0]));
        const void* id = identity(roots[i]);
        CHECK(id);
        if (i < types) {
            CHECK(std::find(ids.begin(), ids.end(), id) == ids.end());
            ids[index] = id;
        }
        CHECK(id == ids[index]);
    }
    const double gcNs = medianNs([&] { CHECK(yk_gc_collect(space) == YK_OK); });
    report(space, "growth", objects, types, gcNs);
    // 解除根后绑定会被清扫，须在列表仍存活时比较元数据开销
    const auto live = ykrt_concrete_stats(space);
    // 列表和其私有的 Array<T> 分别保留具体身份，同型对象共用绑定
    CHECK(live.binding_count == 2u * static_cast<size_t>(types));
    for (void* root : roots)
        CHECK(yk_root_remove(space, root) == YK_OK);
    CHECK(yk_gc_collect(space) == YK_OK);
    CHECK(ykrt_concrete_stats(space).binding_count == 0);
    return concreteBytes(live);
}

using Samples = std::array<void*, 5>;

void roundTrip(YkSpace* space, Samples lists) {
    auto* witness = bind(space, "check", "witness", {}, "Int");
    CHECK(callInt(space, witness) == 1);
    CHECK(yk_func_handle_release(space, witness) == YK_OK);
    const char* listSig = "std.List<String>";
    const YkHostFuncSig sig{0, 1, &listSig, "Int"};
    int32_t size = -1;
    CHECK(yk_space_call(space, "check", "sizeOf", &sig, &lists[0], &size) == YK_OK && size == 0);
    CHECK(yk_space_call(space, "check", "sizeOf", &sig, &lists[1], &size) == YK_ERR_INVALID_ARG);
    auto* mask = bind(space, "check", "mask", {"AnyRef"}, "Int");
    auto* classify = bind(space, "check", "classify", {"AnyRef"}, "Int");
    auto* through = bind(space, "check", "through", {"Int"}, "Int");
    const char* targets[] = {"std.List<String>", "std.List<maker.Item>", "std.List<maker.Item?>", "std.List<std.ArrayList<maker.Item>>", "std.List<std.ArrayList<maker.Item?>>"};
    for (int32_t i = 0; i < 5; ++i) {
        CHECK(callInt(space, mask, &lists[i]) == (33 << i));
        CHECK(callInt(space, classify, &lists[i]) == i);
        CHECK(callInt(space, through, &i) == i);
        auto* take = bind(space, "check", ("take" + std::to_string(i)).c_str(), {targets[i]}, "Int");
        for (int j = 0; j < 5; ++j) {
            int32_t result = -1;
            const auto status = yk_func_handle_call(space, take, &lists[j], &result);
            CHECK(i == j ? status == YK_OK && result == 0 : status == YK_ERR_INVALID_ARG && result == -1);
        }
        CHECK(yk_func_handle_release(space, take) == YK_OK);
    }
    for (auto* handle : {mask, classify, through})
        CHECK(yk_func_handle_release(space, handle) == YK_OK);
}

// 跨空间提供同一具体类型的空列表，保证拒绝原因不能仅靠实参不同解释
void rejectInputs(YkSpace* space, const std::string& dir, bool makerVm, void* local) {
    YkSpace* other = yk_space_create();
    CHECK(other && yk_space_register_std_natives(other) == YK_OK);
    load(other, dir, "std", makerVm);
    load(other, dir, "maker", makerVm);
    auto* make = bind(other, "maker", "make", {"Int"}, "AnyRef");
    void* foreign = makeList(other, make, 0);
    CHECK(yk_root_add(other, foreign) == YK_OK);
    CHECK(identity(local) != identity(foreign));
    CHECK(yk_root_add(space, foreign) == YK_ERR_INVALID_ARG);
    void* text = yk_string_from_cstr(space, "not a list");
    CHECK(text && yk_root_add(space, text) == YK_OK);
    auto* take = bind(space, "check", "take0", {"std.List<String>"}, "Int");
    CHECK(callInt(space, take, &local) == 0);
    // 与样本完全相同的物理描述符，但刻意不经过带实参的分配入口
    const auto* td = physical(local);
    void* unbound = yk_alloc(space, td, td->heap_size);
    CHECK(unbound && yk_root_add(space, unbound) == YK_OK);
    for (void* invalid : {text, foreign, unbound, static_cast<void*>(nullptr)}) {
        int32_t result = -1;
        CHECK(yk_func_handle_call(space, take, &invalid, &result) == YK_ERR_INVALID_ARG && result == -1);
    }
    CHECK(yk_root_remove(space, unbound) == YK_OK);
    CHECK(yk_func_handle_release(space, take) == YK_OK);
    CHECK(yk_root_remove(space, text) == YK_OK);
    CHECK(yk_root_remove(other, foreign) == YK_OK);
    CHECK(yk_func_handle_release(other, make) == YK_OK);
    CHECK(yk_space_destroy(other) == YK_OK);
}

void calls(YkSpace* space, YkFuncHandle* make, const Samples& lists) {
    // 构造计时不含逐个登记显式根的线性查找，使用同一已解析入口
    const bool stress = yk_space_get_gc_stress(space) != 0;
    const int allocations = stress ? 16 : 2048;
    int32_t n = stress ? 64 : 100000;
    const double makeNs = medianNs([&] {
                              for (int i = 0; i < allocations; ++i)
                                  makeList(space, make, 0);
                          }) /
                          allocations;
    CHECK(yk_gc_collect(space) == YK_OK);
    auto* plain = bind(space, "check", "plain", {"Int"}, "Int");
    YkGcStats before{}, after{};
    yk_gc_stats(space, &before);
    const auto metadata = concreteBytes(ykrt_concrete_stats(space));
    const double plainNs = medianNs([&] { CHECK(callInt(space, plain, &n) == n); }) / n;
    yk_gc_stats(space, &after);
    CHECK(before.total_alloc_bytes == after.total_alloc_bytes && concreteBytes(ykrt_concrete_stats(space)) == metadata);
    CHECK(yk_func_handle_release(space, plain) == YK_OK);
    std::printf("calls allocations=%d iterations=%d makeNs=%.2f plainNs=%.2f plainGcBytes=%zu", allocations, n, makeNs, plainNs, after.total_alloc_bytes - before.total_alloc_bytes);
    struct Args {
        void* m_obj;
        int32_t m_count;
    } args{lists[1], n};
    auto* loop = bind(space, "check", "loop", {"AnyRef", "Int"}, "Int");
    const double loopNs = medianNs([&] { CHECK(callInt(space, loop, &args) == n); }) / n;
    CHECK(yk_func_handle_release(space, loop) == YK_OK);
    std::printf(" classifyNs=%.2f", loopNs);
    std::puts("");
}

#ifndef YK_M6EX2_AOT_ONLY
void inspectVm(YkSpace* space, bool makerVm, bool checkVm) {
    auto* vm = static_cast<YkVmSpaceState*>(space->vm_state);
    uint32_t bodies = 0, steps = 0;
    for (uint32_t i = 0; i < vm->module_count; ++i) {
        const auto* module = vm->modules[i]->module;
        for (uint32_t j = 0; j < module->func_count; ++j) {
            const auto& fn = module->funcs[j];
            if (fn.insn_count && !std::strcmp(module->name, "check") && !std::strcmp(fn.name, "step")) {
                ++steps;
                CHECK(fn.param_count == 1);
            }
            if (fn.insn_count && !std::strcmp(module->name, "maker") && std::strstr(fn.name, "fresh")) {
                ++bodies;
                CHECK(fn.param_count == 1);
                std::printf("factory name=%s params=%u instructions=%u\n", fn.name, unsigned(fn.param_count), fn.insn_count);
            }
        }
    }
    CHECK(bodies == unsigned(makerVm) && steps == unsigned(checkVm));
}

std::vector<uint8_t> readBytes(const std::string& path) {
    std::ifstream stream(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

void replace(YkSpace* space, const std::string& dir, YkFuncHandle* make, const Samples& lists, int count) {
    auto* revision = bind(space, "maker", "revision", {}, "Int");
    CHECK(callInt(space, revision) == 1);
    std::array<const void*, 5> oldIds;
    std::transform(lists.begin(), lists.end(), oldIds.begin(), identity);
    const auto* owner = static_cast<const YkVmLoadedModule*>(physical(lists[0])->vm_module);
    CHECK(owner);
    const std::string layoutOwner = owner->module->name;
    CHECK(layoutOwner == "std" || layoutOwner == "maker");
    const auto before = ykrt_concrete_stats(space);
    const auto version = ykrt_space_hot_swap_generation(space);
    const auto first = readBytes(dir + "/maker.ykb");
    const auto second = readBytes(dir + "/maker_v2.ykb");
    const auto bad = readBytes(dir + "/maker_bad.ykb");
    CHECK(!first.empty() && !second.empty() && !bad.empty());
    report(space, "before", 5, 5);
    double totalNs = 0;
    for (int i = 0; i < count; ++i) {
        const auto& patch = i % 2 ? first : second;
        const auto address = reinterpret_cast<uintptr_t>(physical(lists[0]));
        totalNs += measureNs([&] { CHECK(yk_space_hot_replace_module(space, patch.data(), patch.size()) == YK_OK); });
        CHECK((reinterpret_cast<uintptr_t>(physical(lists[0])) != address) == (layoutOwner == "maker"));
        CHECK(yk_gc_collect(space) == YK_OK);
        CHECK(callInt(space, revision) == (i % 2 ? 1 : 2));
        CHECK(ykrt_space_hot_swap_generation(space) == version + i + 1);
        roundTrip(space, lists);
        for (int j = 0; j < 5; ++j)
            CHECK(identity(lists[j]) == oldIds[j] && identity(makeList(space, make, j)) == oldIds[j]);
    }
    CHECK(yk_gc_collect(space) == YK_OK);
    report(space, "after", 5, 5);
    const auto after = ykrt_concrete_stats(space);
    CHECK(before.node_count == after.node_count && before.rep_count == after.rep_count);
    CHECK(concreteBytes(before) == concreteBytes(after) && before.rep_name_bytes == after.rep_name_bytes && before.rep_table_bytes == after.rep_table_bytes);
    CHECK(yk_space_hot_replace_module(space, bad.data(), bad.size()) == YK_ERR_BAD_MODULE);
    const std::string reason = yk_space_last_error(space);
    CHECK(reason.find("layout") != std::string::npos || reason.find("representation") != std::string::npos);
    CHECK(ykrt_space_hot_swap_generation(space) == version + count && callInt(space, revision) == (count % 2 ? 2 : 1));
    CHECK(ykrt_concrete_stats(space).node_count == after.node_count);
    roundTrip(space, lists);
    std::printf("hot replacements=%d averageUs=%.2f rejected=%s\n", count, totalNs / 1000 / count, reason.c_str());
    // 相同标准库也实际换代，核对物理布局归属、活对象身份和回收
    const auto stdBytes = readBytes(dir + "/std.ykb");
    const auto oldLayout = reinterpret_cast<uintptr_t>(physical(lists[0]));
    CHECK(!stdBytes.empty() && yk_space_hot_replace_module(space, stdBytes.data(), stdBytes.size()) == YK_OK);
    CHECK(ykrt_space_hot_swap_generation(space) == version + count + 1);
    const auto* current = physical(lists[0]);
    CHECK((reinterpret_cast<uintptr_t>(current) != oldLayout) == (layoutOwner == "std"));
    CHECK(yk_gc_collect(space) == YK_OK);
    roundTrip(space, lists);
    // 独立检查迁移日志的提交及回滚分支，副本只在本函数内生效，退出前换回真实布局
    YkTypeDesc copy = *current;
    for (int stage = 0; stage < 3; ++stage) {
        const bool rollback = stage == 0;
        const auto pair = stage == 2 ? YkDescMigrationPair{&copy, current} : YkDescMigrationPair{current, &copy};
        YkHeapMigrationUndo* undo = nullptr;
        CHECK(ykrt_space_begin_candidate_migrations(space, &pair, 1, nullptr, nullptr, &undo) == YK_OK);
        CHECK(yk_gc_collect(space) == YK_OK);
        for (int j = 0; j < 5; ++j)
            CHECK(physical(lists[j]) == pair.new_td && identity(lists[j]) == oldIds[j]);
        ykrt_space_end_candidate_migrations(space, undo, rollback);
        CHECK(physical(lists[0]) == (rollback ? pair.old_td : pair.new_td));
    }
    CHECK(yk_gc_collect(space) == YK_OK);
    for (int i = 0; i < 5; ++i) {
        void* fresh = makeList(space, make, i);
        CHECK(physical(lists[i]) == physical(fresh));
        CHECK(identity(lists[i]) == oldIds[i] && identity(fresh) == oldIds[i]);
    }
    roundTrip(space, lists);
    CHECK(yk_gc_collect(space) == YK_OK);
    std::printf("layoutOwner module=%s\n", layoutOwner.c_str());
    report(space, "afterStdCheck", 5, 5);
    CHECK(ykrt_concrete_stats(space).binding_count == before.binding_count);
    CHECK(yk_func_handle_release(space, revision) == YK_OK);
}
#endif

void run(const std::string& dir, bool makerVm, bool checkVm, int objects, int types, int replacements) {
    YkSpace* space = yk_space_create();
    CHECK(space && yk_space_register_std_natives(space) == YK_OK);
    std::printf("pair maker=%s check=%s\n", makerVm ? "VM" : "AOT", checkVm ? "VM" : "AOT");
    const double stdUs = load(space, dir, "std", makerVm);
    const double makerUs = load(space, dir, "maker", makerVm);
    const double checkUs = load(space, dir, "check", checkVm);
    std::printf("load stdUs=%.2f makerUs=%.2f checkUs=%.2f\n", stdUs, makerUs, checkUs);
#ifndef YK_M6EX2_AOT_ONLY
    if (makerVm || checkVm)
        inspectVm(space, makerVm, checkVm);
#else
    (void)replacements;
#endif
    auto* make = bind(space, "maker", "make", {"Int"}, "AnyRef");
    CHECK(yk_gc_collect(space) == YK_OK);
    report(space, "loaded", 0, 0);
    const auto initial = ykrt_concrete_stats(space);
    const auto one = growth(space, make, 1, 1);
    CHECK(growth(space, make, objects, 1) == one);
    growth(space, make, objects, 5);
    if (types > 5)
        growth(space, make, objects, types);
    Samples lists;
    for (int i = 0; i < 5; ++i) {
        lists[i] = makeList(space, make, i);
        CHECK(yk_root_add(space, lists[i]) == YK_OK);
    }
    const auto* td = physical(lists[0]);
    std::printf("layout header=%zu desc=%zu list=%u align=%u gcOffsets=%u itables=%u context=%zu space=%zu undo=%zu\n", sizeof(YkObjHeader), sizeof(YkTypeDesc), td->heap_size, td->heap_align, td->ref_offset_count, td->itable_count,
                sizeof(YkTypeContext), sizeof(YkSpace), sizeof(YkHeapUndoEntry));
    roundTrip(space, lists);
    const auto tested = ykrt_concrete_stats(space);
    CHECK(tested.node_count > 0 && tested.binding_count == initial.binding_count + 2u * lists.size());
    rejectInputs(space, dir, makerVm, lists[0]);
    calls(space, make, lists);
    CHECK(yk_gc_collect(space) == YK_OK);
#ifndef YK_M6EX2_AOT_ONLY
    if (makerVm)
        replace(space, dir, make, lists, replacements);
#endif
    for (void* root : lists)
        CHECK(yk_root_remove(space, root) == YK_OK);
    CHECK(yk_func_handle_release(space, make) == YK_OK);
    CHECK(yk_gc_collect(space) == YK_OK);
    report(space, "released", 0, 0);
    CHECK(ykrt_concrete_stats(space).binding_count == initial.binding_count);
    uint32_t active, retiredAot, retiredVm;
    ykrt_space_debug_version_stats(space, &active, &retiredAot, &retiredVm);
    CHECK(retiredAot == 0 && retiredVm == 0);
    CHECK(yk_space_destroy(space) == YK_OK);
}
} // namespace
} // namespace yk

int main(int argc, char** argv) {
    const int objects = argc > 2 ? std::atoi(argv[2]) : 4096;
    const int types = argc > 3 ? std::atoi(argv[3]) : 32;
    const int replacements = argc > 4 ? std::atoi(argv[4]) : 12;
    if (argc < 2 || argc > 5 || objects < types || types < 5 || types > 32 || replacements < 1) {
        std::fprintf(stderr, "Usage: driver <directory> [objects >= types] [types 5..32] [replacements >= 1]\n");
        return 2;
    }
#ifndef YK_M6EX2_AOT_ONLY
    yk_vm_install();
    yk::run(argv[1], true, true, objects, types, replacements);
    yk::run(argv[1], true, false, objects, types, replacements);
    yk::run(argv[1], false, true, objects, types, replacements);
#endif
    yk::run(argv[1], false, false, objects, types, replacements);
    std::puts("OK");
}
