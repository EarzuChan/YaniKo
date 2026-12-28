#include "host_groups.h"
#include "host_support.hpp"
#include "core/space_internal.h"
#include "core/type_sig.h"

#include <array>

namespace {

void checkIdentities() {
    auto* space = yk_space_create();
    auto* other = yk_space_create();
    HOST_REQUIRE(space && other);
    auto context = [space](const char* name) { return yk_type_context(space, 0u, name, 0u); };
    auto pair = context("pkg::pkg.Pair<a::shared.T,b::shared.T>");
    auto a = yk_project_context(space, pair, 0);
    auto b = yk_project_context(space, pair, 1);
    HOST_EXPECT(a.node != b.node && a.node == context("a::shared.T").node, "nominal identity includes the module");
    HOST_EXPECT(a.node != yk_type_context(other, 0, "a::shared.T", 0).node, "independent space");
    YkTypeContext args[] = {a, b};
    HOST_EXPECT(pair.node == yk_compose_context(space, 0, "pkg::pkg.Pair<@0,@1>", args, 2).node, "closed and composed types share identity");
    HOST_EXPECT(pair.node != yk_compose_context(space, 0, "pkg::pkg.Pair<@1,@0>", args, 2).node, "argument order matters");
    HOST_EXPECT(context("Array<a::shared.T?>").node != context("Array<a::shared.T>?").node, "nullable position in a container");
    HOST_EXPECT(context("InlineArray<Int,5>").node != context("InlineArray<Int,6>").node, "integer argument is part of identity");
    const std::array functions{context("Fn(String)->Int?"), context("(Fn(String)->Int)?"), context("ReceiverFn(String)->Int?"), context("SuspendFn(String)->Int?"), context("SuspendReceiverFn(String)->Int?")};
    for (size_t i = 0; i < functions.size(); ++i)
        for (size_t j = 0; j < i; ++j)
            HOST_EXPECT(functions[i].node != functions[j].node, "function receiver, suspension and nullable position");
    auto promoted = yk_nullable_context(space, functions[0]);
    HOST_EXPECT(promoted.node == context("(Fn(String)->Int?)?").node && yk_nullable_context(space, promoted).node == promoted.node, "nullable promotion is idempotent");
    HOST_EXPECT(yk_compose_context(space, 0, "@0!", &promoted, 1).node == functions[0].node && yk_compose_context(space, 0, "@0!", &functions[0], 1).node == functions[0].node, "drop only the outer nullable wrapper");
    constexpr char expr[] = "Fn(@0!,Array<@1?>)->@1";
    HOST_EXPECT(ykrt_validate_context_expr(expr, sizeof(expr) - 1, 2) && !ykrt_validate_context_expr(expr, sizeof(expr) - 1, 1) && !ykrt_validate_context_expr(expr, sizeof(expr), 2), "validate template arity and extent before execution");
    HOST_EXPECT(!ykrt_validate_context_expr("@0", 2, 0) && !ykrt_validate_context_expr("@0?!", 4, 1) && !ykrt_validate_context_expr("Fn()->", 6, 0), "closed expression, qualifier and return type checks");
    char name[128];
    ykrt_context_display(context("pkg::pkg.Holder<(ReceiverFn(String)->Int)?>"), 1, name, sizeof(name));
    HOST_EXPECT(!std::strcmp(name, "Holder<(String.() -> Int)?>?"), "display format is independent of the internal encoding");
    const auto before = ykrt_concrete_stats(space);
    std::string deep = "String";
    std::string wide = "pkg::pkg.Many<String";
    for (int i = 0; i < 64; ++i) {
        wide += ",String";
        deep = "Array<" + deep + ">";
    }
    wide += ">";
    for (const auto& expr : {deep, wide, std::string(4097, 'T'), std::string("pkg::pkg.Payload<a::shared.T,>")}) {
        YkConcreteNode* failed = pair.node;
        HOST_EXPECT(ykrt_register_concrete(space, expr.c_str(), expr.size(), &failed) == YK_ERR_BAD_MODULE && failed == nullptr, "invalid concrete registration");
        const auto after = ykrt_concrete_stats(space);
        HOST_EXPECT(before.node_count == after.node_count && before.table_bytes == after.table_bytes && before.name_bytes == after.name_bytes, "failed registration is atomic");
    }
    auto good = context("pkg::pkg.Payload<a::shared.T>");
    HOST_EXPECT(yk_project_context(space, good, 0).node == a.node, "retry after failure uses existing subtrees");
    HOST_REQUIRE(yk_space_destroy(other) == YK_OK);
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
}

void recordModule(void* dst, const char* module, uint64_t) {
    if (module)
        static_cast<std::vector<std::string>*>(dst)->emplace_back(module);
}

void checkProjectionAndMigration() {
    auto* space = yk_space_create();
    HOST_REQUIRE(space);
    const uint64_t iface = 42u;
    YkTypeDesc td{};
    td.type_id = 41u;
    td.kind = YK_TYPE_CLASS;
    td.heap_size = 32u;
    td.heap_align = 8u;
    td.name = "Duo";
    td.interface_ids = &iface;
    td.interface_count = 1u;
    for (const char* invalid : {"pkg::pkg.Duo/2;api::api.View<@2,Array<@0?>>", "pkg::pkg.Duo/2;api::api.View<A@1,B>", "pkg::pkg.Duo/2;@1", "pkg::pkg.Duo/0;", "!pkg::pkg.Duo;api::api.View<@0>"}) {
        td.projection_sig = invalid;
        HOST_EXPECT(!ykrt_validate_projection(&td), "malformed projection declaration, argument or slot");
    }
    td.projection_sig = "pkg::pkg.Duo/2;api::api.View<@1,Array<@0?>>";
    HOST_REQUIRE(ykrt_validate_projection(&td));
    auto context = [space](const char* name) { return yk_type_context(space, 0u, name, 0u); };
    auto duo = context("pkg::pkg.Duo<model::model.Item?,String>");
    YkConcreteBinding* invalid = nullptr;
    HOST_EXPECT(ykrt_acquire_binding(space, context("other::pkg.Duo<model::model.Item?,String>").node, &td, &invalid) == YK_ERR_BAD_MODULE && !invalid, "wrong declaration cannot bind the same layout");
    auto* obj = static_cast<YkObjHeader*>(ykrt_alloc_context(space, &td, td.heap_size, duo));
    HOST_REQUIRE(yk_root_add(space, obj) == YK_OK);
    auto projected = context("api::api.View<String,Array<model::model.Item?>>");
    HOST_EXPECT(ykrt_matches_context(obj, projected), "reordered projection with composed and nullable argument");
    HOST_EXPECT(!ykrt_matches_context(obj, context("api::api.View<String,Array<model::model.Item>>")), "invariant interface rejection");
    HOST_EXPECT(yk_owner_context(space, obj, iface, 1).node == context("Array<model::model.Item?>").node, "receiver projection");
    YkTypeSig sig;
    const char* key = "api.View<String,Array<model.Item?>>";
    HOST_REQUIRE(ykrt_type_sig_parse(key, std::strlen(key), &sig));
    HOST_EXPECT(ykrt_is_concrete_node(space, obj, &sig, &sig.nodes[0]), "host and generated code agree");
    YkTypeDesc fixed = td;
    fixed.projection_sig = "!pkg::pkg.Fixed;api::api.View<String,Array<model::model.Item?>>";
    HOST_REQUIRE(ykrt_validate_projection(&fixed));
    auto* fixedObj = static_cast<YkObjHeader*>(yk_alloc(space, &fixed, fixed.heap_size));
    HOST_REQUIRE(yk_root_add(space, fixedObj) == YK_OK);
    HOST_EXPECT(ykrt_matches_context(fixedObj, projected) && !ykrt_obj_binding(fixedObj), "fixed projection uses the ordinary descriptor");
    const uint64_t unrelated = iface + 1;
    fixed.interface_ids = &unrelated;
    HOST_EXPECT(!ykrt_matches_context(fixedObj, projected) && !ykrt_is_concrete_node(space, fixedObj, &sig, &sig.nodes[0]), "a textual projection cannot replace a physical interface");
    fixed.interface_ids = &iface;
    std::vector<std::string> modules;
    ykrt_visit_object_context(fixedObj, recordModule, &modules);
    HOST_EXPECT(modules == std::vector<std::string>({"pkg", "api", "model"}), "fixed projection contains a nested suspension dependency");
    auto* text = yk_string_from_cstr(space, "value");
    HOST_EXPECT(ykrt_matches_context(text, context("std::std.Comparable<String>")) && !ykrt_matches_context(text, context("std::std.Comparable<AnyRef>")), "built-in string interface");
    YkTypeDesc copy = td;
    copy.projection_sig = "pkg::pkg.Duo/2;api::api.View<@0,@1>";
    YkDescMigrationPair pair{&td, &copy};
    YkHeapMigrationUndo* undo = nullptr;
    HOST_EXPECT(ykrt_space_begin_candidate_migrations(space, &pair, 1, nullptr, nullptr, &undo) == YK_ERR_BAD_MODULE && !undo, "reject a layout-compatible but logically different projection");
    HOST_EXPECT(ykrt_obj_type_desc(obj) == &td && ykrt_concrete_stats(space).binding_count == 1, "failed candidate did not change the live binding");
    copy.projection_sig = td.projection_sig;
    YkTypeDesc fixedNew = fixed;
    fixedNew.projection_sig = "!pkg::pkg.Fixed;api::api.View<String,Array<model::model.Item>>";
    YkDescMigrationPair mixed[] = {pair, {&fixed, &fixedNew}};
    auto* another = static_cast<YkObjHeader*>(ykrt_alloc_context(space, &td, td.heap_size, duo));
    HOST_EXPECT(ykrt_space_begin_candidate_migrations(space, mixed, 2, nullptr, nullptr, &undo) == YK_ERR_BAD_MODULE && !undo, "reject changed fixed projection in a mixed batch");
    HOST_EXPECT(ykrt_obj_type_desc(another) == &td && ykrt_obj_type_desc(fixedObj) == &fixed && ykrt_concrete_stats(space).binding_count == 1, "failed preparation releases candidate bindings");
    HOST_REQUIRE(yk_root_remove(space, fixedObj) == YK_OK);
    for (int rollback : {1, 0}) {
        HOST_REQUIRE(ykrt_space_begin_candidate_migrations(space, &pair, 1, nullptr, nullptr, &undo) == YK_OK);
        HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
        HOST_EXPECT(ykrt_obj_type_desc(obj) == &copy && ykrt_matches_context(obj, projected), "candidate survives GC");
        ykrt_space_end_candidate_migrations(space, undo, rollback);
        HOST_EXPECT(ykrt_obj_type_desc(obj) == (rollback ? &td : &copy) && ykrt_concrete_identity(obj) == duo.node, "stable identity across rollback and commit");
    }
    HOST_REQUIRE(yk_root_remove(space, obj) == YK_OK && yk_gc_collect(space) == YK_OK);
    HOST_EXPECT(ykrt_concrete_stats(space).binding_count == 0, "no remaining descriptor ownership");
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
}

void checkArrayUpgrade() {
    auto* space = yk_space_create();
    HOST_REQUIRE(space && yk_space_register_std_natives(space) == YK_OK);
    auto* first = reinterpret_cast<YkObjHeader*>(yk_byte_array_new(space, nullptr, 0));
    HOST_REQUIRE(first && yk_root_add(space, first) == YK_OK);
    auto* second = reinterpret_cast<YkObjHeader*>(yk_byte_array_new(space, nullptr, 0));
    HOST_REQUIRE(second && yk_root_add(space, second) == YK_OK);
    HOST_REQUIRE(space->synth_array_desc_count == 1);
    auto* synth = &space->synth_array_descs[0]->desc;
    auto identity = ykrt_concrete_identity(first);
    HOST_REQUIRE(identity && identity == ykrt_concrete_identity(second));
    // 空数组可安全模拟布局不兼容，验证升级失败后能够按原身份重试
    synth->elem_stride = 2;
    HOST_REQUIRE(yk_space_load_module_file(space, YK_STD_YKB_PATH, nullptr, 0u) == YK_OK);
    HOST_EXPECT(ykrt_obj_type_desc(first) == synth && ykrt_obj_type_desc(second) == synth, "incompatible upgrade keeps synthetic layouts");
    synth->elem_stride = 1;
    ykrt_space_upgrade_array_descs(space);
    HOST_REQUIRE(yk_gc_collect(space) == YK_OK);
    HOST_EXPECT(ykrt_obj_type_desc(first) != synth && ykrt_obj_binding(first) == ykrt_obj_binding(second), "array upgrade shares the loaded binding");
    HOST_EXPECT(ykrt_concrete_identity(first) == identity && ykrt_matches_context(second, yk_type_context(space, 0, "std::std.List<UByte>", 0)), "array identity and projection after upgrade");
    HOST_REQUIRE(yk_root_remove(space, first) == YK_OK && yk_root_remove(space, second) == YK_OK);
    HOST_REQUIRE(yk_space_destroy(space) == YK_OK);
}

} // namespace

int runConcreteTests() {
    const auto start = hosttest::failures();
    checkIdentities();
    checkProjectionAndMigration();
    checkArrayUpgrade();
    return hosttest::failures() - start;
}
