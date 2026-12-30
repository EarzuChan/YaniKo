#include "module_support.hpp"

YK_TEST(symtype_unknown_and_capture_keys) {
    // 1. SymTypeTable 须严格区分 Unknown、InstDependent 与已知形参，并递归识别嵌套未知/实例依赖及保留可空性
    {
        yk::TypeTable types;
        yk::SymTypeTable st;
        constexpr yk::SymDeclId ownerDecl = 1u;
        constexpr yk::SymDeclId funcDecl = 2u;
        const yk::SymDeclScope scope{{ownerDecl, true}, {funcDecl, false}};
        yk::SymTypeId tpO0 = st.internTypeParam(ownerDecl, true, 0u);
        yk::SymTypeId tpF0 = st.internTypeParam(funcDecl, false, 0u);
        yk::SymTypeId unk = st.unknown();
        yk::SymTypeId dep = st.instDependent();
        YK_ASSERT_TRUE(st.isUnknown(unk));
        YK_ASSERT_FALSE(st.isInstDependent(unk));
        YK_ASSERT_TRUE(st.isInstDependent(dep));
        YK_ASSERT_FALSE(st.isUnknown(dep));
        YK_ASSERT_EQ(st.format(unk, true, types, scope), std::string("#unknown"));
        YK_ASSERT_EQ(st.format(dep, true, types, scope), std::string("#inst-dep"));
        YK_ASSERT_EQ(st.format(tpO0, false, types, scope), std::string("#param:0"));
        YK_ASSERT_EQ(st.format(tpF0, false, types, scope), std::string("#fparam:0"));

        // 可空包装不得塌缩 Unknown 或 InstDependent
        yk::SymTypeId nulUnk = st.internNullable(unk);
        yk::SymTypeId nulDep = st.internNullable(dep);
        YK_ASSERT_TRUE(nulUnk != unk);
        YK_ASSERT_TRUE(nulDep != dep);
        YK_ASSERT_EQ(st.format(nulUnk, true, types, scope), std::string("#unknown?"));
        YK_ASSERT_EQ(st.format(nulDep, true, types, scope), std::string("#inst-dep?"));

        // 递归检测覆盖 List / Array / Nullable / Function / VarBox / Sam
        yk::SymTypeId listUnk = st.internGeneric("std.List", {unk});
        yk::SymTypeId arrUnk = st.internBuiltinArray(unk);
        yk::SymTypeId fnArgUnk = st.internFunction(false, {unk}, st.internConcreteLeaf(types.intType()));
        yk::SymTypeId fnRetUnk = st.internFunction(false, {}, unk);
        yk::SymTypeId vbUnk = st.internVarBox(unk);
        yk::SymTypeId samUnk = st.internSam(unk);
        yk::SymTypeId listDep = st.internGeneric("std.List", {dep});
        for (yk::SymTypeId id : {listUnk, arrUnk, nulUnk, fnArgUnk, fnRetUnk, vbUnk, samUnk, st.invalid()}) {
            YK_ASSERT_TRUE(st.containsUnknown(id));
            YK_ASSERT_TRUE(st.containsUnproven(id));
        }
        YK_ASSERT_TRUE(st.containsInstDependent(listDep));
        YK_ASSERT_FALSE(st.containsUnknown(listDep));
        YK_ASSERT_TRUE(st.containsUnproven(listDep));

        // 缺失形参绑定须退化为 Unknown（而非 InstDependent 或静默保留）
        yk::SymTypeId subMissingFunc = st.substitute(st.internGeneric("std.List", {tpF0}), yk::SymTypeSubst(funcDecl, {}));
        YK_ASSERT_TRUE(st.containsUnknown(subMissingFunc));
        YK_ASSERT_FALSE(st.containsInstDependent(subMissingFunc));
        // 所有者实参非空但越界时同样须退化为 Unknown
        yk::SymTypeId subMissingOwner = st.substitute(st.internTypeParam(ownerDecl, true, 1u), yk::SymTypeSubst(ownerDecl, {tpO0}));
        YK_ASSERT_TRUE(st.isUnknown(subMissingOwner));
        // 所有者声明未登记时属于仍有效的外层环境，保留 O:0 供内层函数调用组合；登记但没有实参则是缺失映射
        YK_ASSERT_EQ(st.substitute(tpO0, yk::SymTypeSubst(funcDecl, {st.internConcreteLeaf(types.intType())})), tpO0);
        YK_ASSERT_TRUE(st.isUnknown(st.substitute(tpO0, yk::SymTypeSubst(ownerDecl, {}))));
    }

    // 2. 实际 .ykb 产物中 ident(a) 与 when(flag) 推断捕获均须保留 #tp:F0 / #tp:F1 来源键，不得再产出 #inst-dep:#inst-dep
    auto dumpCaptureKeys = [](const std::string& src) {
        YkCompileOptions opts{};
        opts.module_name = "zz";
        opts.file_path = "zz.yk";
        opts.source_utf8 = src.data();
        opts.source_len = src.size();
        opts.mode = YK_COMPILE_BYTECODE;
        opts.arch = YK_ARCH_X64;
        std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> res(yk_compile(&opts), yk_compile_result_destroy);
        YK_ASSERT_TRUE(res != nullptr && yk_compile_succeeded(res.get()) == 1);
        size_t sz = 0;
        const uint8_t* ptr = yk_compile_output_bytes(res.get(), &sz);
        char errBuf[256] = {0};
        YkVmModule* mod = ykvm_load_module(ptr, sz, errBuf, sizeof(errBuf));
        YK_ASSERT_TRUE(mod != nullptr);
        std::string keys;
        for (uint32_t fi = 0u; fi < mod->func_count; ++fi) {
            if (mod->funcs[fi].mig_closure_kind == (uint8_t)YK_YKB_FN_LAMBDA && mod->funcs[fi].mig_primary_key != nullptr) {
                keys += mod->funcs[fi].mig_primary_key;
                keys += "\n";
            }
        }
        ykvm_free_module(mod);
        return keys;
    };
    const std::string capIdV1 = "namespace zz\ninternal class Item(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\ninternal fun <Z> ident(z: Z): Z = z\n"
                                "internal fun <A: AnyRef, B: AnyRef> make(a: A, b: B, c: Cell<B>): () -> Int { val x = ident(a); val y = b; return { val u: AnyRef = x; val w: AnyRef = y; c.v = y; 0 } }\n"
                                "internal val cell = Cell<Item>(Item(1))\ninternal val held = make<String, Item>(\"x\", Item(1), cell)\npublic fun probe(): Int = 0\n";
    const std::string capIdV2 = "namespace zz\ninternal class Item(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\ninternal fun <Z> ident(z: Z): Z = z\n"
                                "internal fun <A: AnyRef, B: AnyRef> make(a: A, b: B, c: Cell<B>): () -> Int { val x = ident(b); val y = b; return { val u: AnyRef = x; val w: AnyRef = y; c.v = x; 0 } }\n"
                                "internal val cell = Cell<Item>(Item(1))\ninternal val held = make<String, Item>(\"x\", Item(1), cell)\npublic fun probe(): Int = 0\n";
    std::string k1 = dumpCaptureKeys(capIdV1);
    std::string k2 = dumpCaptureKeys(capIdV2);
    YK_ASSERT_CONTAINS(k1, "local:x#0@blk#1:val:#tp:F0:#tp:F0");
    YK_ASSERT_CONTAINS(k2, "local:x#0@blk#1:val:#tp:F1:#tp:F1");
    YK_ASSERT_TRUE(k1.find("#inst-dep") == std::string::npos && k2.find("#inst-dep") == std::string::npos);

    const std::string whenV1 =
        "namespace zz\ninternal class Item(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\n"
        "internal fun <A: AnyRef, B: AnyRef> make(flag: Boolean, a: A, b: B, c: Cell<B>): () -> Int { val x = when (flag) { true -> a; else -> a }; val y = b; return { val u: AnyRef = x; val w: AnyRef = y; c.v = y; 0 } }\n"
        "internal val cell = Cell<Item>(Item(1))\ninternal val held = make<String, Item>(true, \"x\", Item(1), cell)\npublic fun probe(): Int = 0\n";
    const std::string whenV2 =
        "namespace zz\ninternal class Item(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\n"
        "internal fun <A: AnyRef, B: AnyRef> make(flag: Boolean, a: A, b: B, c: Cell<B>): () -> Int { val x = when (flag) { true -> b; else -> b }; val y = b; return { val u: AnyRef = x; val w: AnyRef = y; c.v = x; 0 } }\n"
        "internal val cell = Cell<Item>(Item(1))\ninternal val held = make<String, Item>(true, \"x\", Item(1), cell)\npublic fun probe(): Int = 0\n";
    std::string wk1 = dumpCaptureKeys(whenV1);
    std::string wk2 = dumpCaptureKeys(whenV2);
    YK_ASSERT_CONTAINS(wk1, "local:x#0@blk#1:val:#tp:F0:#tp:F0");
    YK_ASSERT_CONTAINS(wk2, "local:x#0@blk#1:val:#tp:F1:#tp:F1");
    YK_ASSERT_TRUE(wk1.find("#inst-dep") == std::string::npos && wk2.find("#inst-dep") == std::string::npos);

    // 3. vm_compat 绝不允许 #inst-dep == #inst-dep、#unknown == #unknown、#invalid == #invalid、嵌套未知或空键互相证明兼容
    auto compileMod = [](const std::string& src) {
        YkCompileOptions opts{};
        opts.module_name = "zz";
        opts.file_path = "zz.yk";
        opts.source_utf8 = src.data();
        opts.source_len = src.size();
        opts.mode = YK_COMPILE_BYTECODE;
        opts.arch = YK_ARCH_X64;
        std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> res(yk_compile(&opts), yk_compile_result_destroy);
        YK_ASSERT_TRUE(res != nullptr && yk_compile_succeeded(res.get()) == 1);
        size_t sz = 0;
        const uint8_t* ptr = yk_compile_output_bytes(res.get(), &sz);
        char errBuf[256] = {0};
        YkVmModule* m = ykvm_load_module(ptr, sz, errBuf, sizeof(errBuf));
        YK_ASSERT_TRUE(m != nullptr);
        return m;
    };
    const std::string cleanFn = "namespace zz\npublic fun f(x: Int): Int = x\n";
    for (const char* marker : {"#inst-dep", "#unknown", "#invalid", "std.List<#unknown>", ""}) {
        YkVmModule* om = compileMod(cleanFn);
        YkVmModule* nm = compileMod(cleanFn);
        char* oldKey = om->funcs[0].mig_primary_key;
        char* newKey = nm->funcs[0].mig_primary_key;
        std::string patched = std::string("zz.f|") + marker;
        om->funcs[0].mig_primary_key = (marker[0] == '\0') ? const_cast<char*>("") : const_cast<char*>(patched.c_str());
        nm->funcs[0].mig_primary_key = (marker[0] == '\0') ? const_cast<char*>("") : const_cast<char*>(patched.c_str());
        om->funcs[0].mig_closure_kind = (uint8_t)YK_YKB_FN_LAMBDA;
        nm->funcs[0].mig_closure_kind = (uint8_t)YK_YKB_FN_LAMBDA;
        YkVmCompatPlan plan{};
        char reason[256] = {0};
        YkVmCompatStatus st = ykvm_compat_build_plan(om, nm, nullptr, nullptr, &plan, reason, sizeof(reason));
        YK_ASSERT_EQ(st, YK_VM_COMPAT_INCOMPATIBLE);
        if (marker[0] != '\0') {
            YK_ASSERT_CONTAINS(std::string(reason), "unproven");
        } else {
            YK_ASSERT_CONTAINS(std::string(reason), "missing");
        }
        ykvm_compat_free_plan(&plan);
        om->funcs[0].mig_primary_key = oldKey;
        nm->funcs[0].mig_primary_key = newKey;
        ykvm_free_module(om);
        ykvm_free_module(nm);
    }
    // 同样校验顶层变量未知键/空键不得匹配
    {
        const std::string cleanGlob = "namespace zz\npublic val g: Int = 1\n";
        for (const char* marker : {"#inst-dep", "#unknown", "#invalid", "std.List<#unknown>", ""}) {
            YkVmModule* om = compileMod(cleanGlob);
            YkVmModule* nm = compileMod(cleanGlob);
            YK_ASSERT_TRUE(om->global_count == 1u && nm->global_count == 1u);
            char* oldT = om->global_descs[0].mig_type_key;
            char* newT = nm->global_descs[0].mig_type_key;
            om->global_descs[0].mig_type_key = const_cast<char*>(marker);
            nm->global_descs[0].mig_type_key = const_cast<char*>(marker);
            YkVmCompatPlan plan{};
            char reason[256] = {0};
            YkVmCompatStatus st = ykvm_compat_build_plan(om, nm, nullptr, nullptr, &plan, reason, sizeof(reason));
            YK_ASSERT_EQ(st, YK_VM_COMPAT_INCOMPATIBLE);
            YK_ASSERT_CONTAINS(std::string(reason), "unproven");
            ykvm_compat_free_plan(&plan);
            om->global_descs[0].mig_type_key = oldT;
            nm->global_descs[0].mig_type_key = newT;
            ykvm_free_module(om);
            ykvm_free_module(nm);
        }
    }
}

YK_TEST(declaration_scoped_substitution) {
    yk::TypeTable types;
    yk::SymTypeTable st;
    // 两个类与两个函数各自声明 0 号形参，编号相同但身份不同
    constexpr yk::SymDeclId classA = 1u;
    constexpr yk::SymDeclId classB = 2u;
    constexpr yk::SymDeclId funcA = 3u;
    constexpr yk::SymDeclId funcB = 4u;
    const yk::SymTypeId a0 = st.internTypeParam(classA, true, 0u);
    const yk::SymTypeId a1 = st.internTypeParam(classA, true, 1u);
    const yk::SymTypeId b0 = st.internTypeParam(classB, true, 0u);
    const yk::SymTypeId f0 = st.internTypeParam(funcA, false, 0u);
    const yk::SymTypeId g0 = st.internTypeParam(funcB, false, 0u);
    const yk::SymTypeId str = st.internConcreteLeaf(types.stringType());
    const yk::SymTypeId num = st.internConcreteLeaf(types.intType());
    YK_ASSERT_TRUE(a0 != b0 && f0 != g0 && a0 != f0);

    // 1. 完整、混合与多级替换：实参自身的形参不得被再次替换
    YK_ASSERT_EQ(st.substitute(a0, yk::SymTypeSubst(classA, {str, num})), str);
    YK_ASSERT_EQ(st.substitute(f0, yk::SymTypeSubst(funcA, {num})), num);
    yk::SymTypeSubst mixed(classA, {str, b0});
    mixed.bind(funcA, {st.internNullable(g0)});
    YK_ASSERT_EQ(st.substitute(st.internGeneric("zz.Pair", {a1, f0}), mixed), st.internGeneric("zz.Pair", {b0, st.internNullable(g0)}));
    YK_ASSERT_EQ(st.substitute(st.internGeneric("zz.Pair", {a0, a1}), yk::SymTypeSubst(classA, {a1, a0})), st.internGeneric("zz.Pair", {a1, a0}));
    const yk::SymTypeId viaB = st.substitute(a0, yk::SymTypeSubst(classA, {st.internGeneric("std.List", {b0})}));
    YK_ASSERT_EQ(st.substitute(viaB, yk::SymTypeSubst(classB, {f0})), st.internGeneric("std.List", {f0}));

    // 2. 部分替换只保留未登记声明的形参；登记而缺少实参一律为未知，不得保留被调声明的形参
    YK_ASSERT_EQ(st.substitute(st.internGeneric("zz.Pair", {a0, f0}), yk::SymTypeSubst(funcA, {num})), st.internGeneric("zz.Pair", {a0, num}));
    YK_ASSERT_EQ(st.substitute(a0, yk::SymTypeSubst()), a0);
    YK_ASSERT_EQ(st.substitute(str, yk::SymTypeSubst(classA, {})), str);
    YK_ASSERT_TRUE(st.isUnknown(st.substitute(a0, yk::SymTypeSubst(classA, {}))));
    YK_ASSERT_TRUE(st.isUnknown(st.substitute(a1, yk::SymTypeSubst(classA, {str}))));
    YK_ASSERT_TRUE(st.isUnknown(st.substitute(a0, yk::SymTypeSubst(classA, {st.invalid()}))));

    // 3. 各类包装都须递归替换，缺失证据不得被外层掩盖
    const auto wrap = [&](yk::SymTypeId e) {
        return std::vector<yk::SymTypeId>{st.internNullable(e),
                                          st.internGeneric("zz.Hold", {e}),
                                          st.internBuiltinArray(e),
                                          st.internInlineArray(e, 4u),
                                          st.internRawArray(e),
                                          st.internVarBox(e),
                                          st.internFunction(false, {e}, num),
                                          st.internFunction(true, {num}, e),
                                          st.internSam(st.internGeneric("zz.Fn", {e})),
                                          st.internGeneric("zz.Hold", {st.internNullable(st.internGeneric("std.List", {e}))})};
    };
    const std::vector<yk::SymTypeId> open = wrap(a0);
    const std::vector<yk::SymTypeId> closed = wrap(f0);
    const std::vector<yk::SymTypeId> dependent = wrap(st.instDependent());
    for (size_t i = 0; i < open.size(); ++i) {
        YK_ASSERT_EQ(st.substitute(open[i], yk::SymTypeSubst(classA, {f0})), closed[i]);
        const yk::SymTypeId missing = st.substitute(open[i], yk::SymTypeSubst(classA, {}));
        YK_ASSERT_TRUE(st.containsUnknown(missing));
        YK_ASSERT_FALSE(st.dependsOnTypeParam(missing));
        YK_ASSERT_EQ(st.substitute(open[i], yk::SymTypeSubst(classA, {st.instDependent()})), dependent[i]);
        YK_ASSERT_TRUE(st.containsUnproven(dependent[i]));
        YK_ASSERT_FALSE(st.containsUnknown(dependent[i]));
    }

    // 4. 同编号形参只在其所属声明的环境内有效，离开后格式化为未知而不是借用本地编号
    const yk::SymDeclScope callerScope{{classB, true}, {funcB, false}};
    YK_ASSERT_TRUE(st.isClosedOver(st.internGeneric("zz.Pair", {b0, g0}), callerScope));
    YK_ASSERT_FALSE(st.isClosedOver(st.internGeneric("zz.Hold", {a0}), callerScope));
    YK_ASSERT_FALSE(st.isClosedOver(f0, callerScope));
    YK_ASSERT_EQ(st.format(b0, true, types, callerScope), std::string("#tp:O0"));
    YK_ASSERT_EQ(st.format(g0, true, types, callerScope), std::string("#tp:F0"));
    YK_ASSERT_EQ(st.format(a0, true, types, callerScope), std::string("#unknown"));
    YK_ASSERT_EQ(st.format(st.internGeneric("zz.Hold", {f0}), true, types, callerScope), std::string("zz.Hold<#unknown>"));
    // 同类声明嵌套时按层级区分，外层声明的键保持不变
    const yk::SymDeclScope nestedScope{{classB, true}, {funcB, false}, {funcA, false}};
    YK_ASSERT_EQ(st.format(g0, true, types, nestedScope), std::string("#tp:F0"));
    YK_ASSERT_TRUE(st.format(f0, true, types, nestedScope) != st.format(g0, true, types, nestedScope));

    // 5. 可绑定可空类型的形参去空后是另一类型；上界已排除可空实参时去空即自身，替换后按实参重新判定
    const yk::SymTypeId bounded = st.internTypeParam(funcB, false, 1u, true);
    YK_ASSERT_EQ(st.nonNull(bounded), bounded);
    YK_ASSERT_EQ(st.nonNull(st.internNullable(str)), str);
    const yk::SymTypeId g0NonNull = st.nonNull(g0);
    YK_ASSERT_TRUE(g0NonNull != g0 && st.nonNull(st.internNullable(g0)) == g0NonNull && st.nonNull(g0NonNull) == g0NonNull);
    YK_ASSERT_EQ(st.internNullable(g0NonNull), st.internNullable(g0));
    YK_ASSERT_EQ(st.format(g0NonNull, true, types, callerScope), std::string("#tp:F0!"));
    YK_ASSERT_EQ(st.substitute(g0NonNull, yk::SymTypeSubst(funcB, {st.internNullable(str)})), str);
    YK_ASSERT_EQ(st.substitute(g0NonNull, yk::SymTypeSubst(funcB, {b0})), st.nonNull(b0));
    YK_ASSERT_TRUE(st.isUnknown(st.substitute(g0NonNull, yk::SymTypeSubst(funcB, {}))));

    // 6. 用 == 与 null 比较不收窄 AnyRef、接口与函数类型，形参绑定为它们时保持原样，因此与去空是两种类型
    const yk::SymTypeId any = st.internConcreteLeaf(types.anyRefType());
    st.setNullCheckRule([&](const yk::SymTypeNode& node) { return node.concreteType == types.anyRefType(); });
    const yk::SymTypeId g0Checked = st.nullChecked(g0);
    const yk::SymTypeId boundedChecked = st.nullChecked(st.internNullable(bounded));
    YK_ASSERT_TRUE(g0Checked != g0 && g0Checked != g0NonNull && st.nullChecked(g0Checked) == g0Checked && st.nonNull(g0Checked) == g0NonNull);
    YK_ASSERT_TRUE(boundedChecked != bounded && st.nonNull(boundedChecked) == bounded && st.nullChecked(bounded) == bounded);
    YK_ASSERT_EQ(st.internNullable(g0Checked), st.internNullable(g0));
    YK_ASSERT_EQ(st.nullChecked(st.internNullable(str)), str);
    YK_ASSERT_EQ(st.nullChecked(st.internNullable(any)), st.internNullable(any));
    YK_ASSERT_EQ(st.format(g0Checked, true, types, callerScope), std::string("#tp:F0~"));
    YK_ASSERT_EQ(st.format(boundedChecked, true, types, callerScope), std::string("#tp:F1?~"));
    YK_ASSERT_EQ(st.substitute(g0Checked, yk::SymTypeSubst(funcB, {st.internNullable(str), str})), str);
    YK_ASSERT_EQ(st.substitute(g0Checked, yk::SymTypeSubst(funcB, {st.internNullable(any), str})), st.internNullable(any));
    YK_ASSERT_EQ(st.substitute(boundedChecked, yk::SymTypeSubst(funcB, {str, b0})), st.nullChecked(st.internNullable(b0)));
    // 去空 < 比较后 < 自身 < 可空；自身与比较后的可空形态孰宽取决于实例
    const std::vector<yk::SymTypeId> widths = {g0NonNull, g0Checked, g0, st.internNullable(g0)};
    for (size_t i = 0; i < widths.size(); ++i) {
        for (size_t j = i; j < widths.size(); ++j) {
            YK_ASSERT_TRUE(st.isSameCore(widths[i], widths[j]));
            YK_ASSERT_EQ(st.narrower(widths[i], widths[j]), widths[i]);
            YK_ASSERT_EQ(st.wider(widths[j], widths[i]), widths[j]);
        }
    }
    YK_ASSERT_TRUE(st.isUnknown(st.wider(g0, st.nullChecked(st.internNullable(g0)))));
    YK_ASSERT_FALSE(st.isSameCore(g0, b0));
}

YK_TEST(receiver_origin_in_artifacts) {
    // 以真实前端产出的 .ykb 核对捕获键，并用 VM 与 ykdev 共用的静态判据检查更新资格
    using ModulePtr = std::unique_ptr<YkVmModule, decltype(&ykvm_free_module)>;
    auto compile = [](const std::string& src) {
        YkCompileOptions opts{};
        opts.module_name = "zz";
        opts.file_path = "zz.yk";
        opts.source_utf8 = src.data();
        opts.source_len = src.size();
        opts.mode = YK_COMPILE_BYTECODE;
        opts.arch = YK_ARCH_X64;
        return std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)>(yk_compile(&opts), yk_compile_result_destroy);
    };
    auto load = [&](const std::string& src) {
        auto res = compile(src);
        if (res == nullptr || yk_compile_succeeded(res.get()) != 1) {
            throw yk::test::TestFailure("compile failed: " + std::string(res != nullptr && yk_compile_diag_count(res.get()) > 0u ? yk_compile_diag_at(res.get(), 0u)->message : "") + "\n" + src);
        }
        size_t sz = 0;
        const uint8_t* ptr = yk_compile_output_bytes(res.get(), &sz);
        char errBuf[256] = {0};
        ModulePtr mod(ykvm_load_module(ptr, sz, errBuf, sizeof(errBuf)), ykvm_free_module);
        YK_ASSERT_EQ(std::string(errBuf), std::string());
        YK_ASSERT_TRUE(mod != nullptr);
        return mod;
    };
    // 闭包捕获局部变量 x 的“语义类型:存储类型”
    auto originOfX = [](const YkVmModule& mod) {
        std::string found;
        for (uint32_t fi = 0u; fi < mod.func_count; ++fi) {
            const char* raw = mod.funcs[fi].mig_primary_key;
            const std::string key = mod.funcs[fi].mig_closure_kind == static_cast<uint8_t>(YK_YKB_FN_LAMBDA) && raw != nullptr ? raw : "";
            const size_t name = key.find("local:x#");
            // inline 函数自身的独立实例不是调用方的契约
            if (name == std::string::npos || key.find("make") == std::string::npos) {
                continue;
            }
            const size_t begin = key.find(":val:", name) + 5u;
            size_t end = begin;
            for (int depth = 0; end < key.size() && (depth > 0 || (key[end] != ',' && key[end] != ')')); ++end) {
                depth += key[end] == '<' ? 1 : key[end] == '>' ? -1 : 0;
            }
            found = key.substr(begin, end - begin);
        }
        return found;
    };
    auto check = [](const ModulePtr& before, const ModulePtr& after) {
        YkVmCompatPlan plan{};
        char reason[256] = {0};
        const YkVmCompatStatus st = ykvm_compat_build_plan(before.get(), after.get(), nullptr, nullptr, &plan, reason, sizeof(reason));
        ykvm_compat_free_plan(&plan);
        return st == YK_VM_COMPAT_OK ? std::string("compatible") : std::string(reason);
    };

    const std::string decls = "namespace zz\n"
                              "internal class Item(internal val id: Int)\n"
                              "internal class Hold<V>(internal val value: V) {\n"
                              "    internal fun <Z> get(z: Z): V = value\n"
                              "    internal fun <Z> all(z: Z): List<V> = listOf(value)\n"
                              "}\n"
                              "internal class Cell<T>(internal var v: T)\n"
                              "internal class Ref<R>(internal val r: R) { internal operator fun getValue(): R = r }\n"
                              "internal data class Duo<Z>(internal val one: Z, internal val two: Int)\n"
                              "internal interface Src<E> {\n"
                              "    internal fun one(): E\n"
                              "    internal val own: E get() = one()\n"
                              "}\n"
                              "internal class Sub<J, K>(internal val j: J, internal val k: K) : Src<K> { internal override fun one(): K = k }\n"
                              "internal fun interface Task<K> { internal fun call(k: K): () -> Int }\n"
                              "internal typealias Same = Item\n"
                              "internal data struct Sp<P>(internal val p: P, internal val n: Int)\n"
                              "internal fun <Z: AnyRef> Z?.orElse(q: Z): Z = this ?: q\n"
                              "internal inline fun <Z> snap(z: Z): () -> Int {\nval x = z\nreturn { val u = x\n0 }\n}\n"
                              "internal inline fun <Z> snap2(z: Z): () -> Int = snap(z)\n"
                              "internal class Shot<T>(internal val t: T) { internal inline fun snap(): () -> Int {\nval x = t\nreturn { val u = x\n0 }\n} }\n"
                              "internal fun <Q, R> with2(q: Q, f: Q.() -> R): R = q.f()\n"
                              "internal fun <Q, R> run2(q: Q, f: (Q) -> R): R = f(q)\n"
                              "internal fun <K> useTask(k: K, f: Task<K>): () -> Int = f.call(k)\n"
                              "internal class Keep {\n"
                              "    internal fun text(): String = Hold(\"k\").get(1)\n"
                              "    internal fun item(): Item = Hold(Item(2)).get(1)\n"
                              "}\n";
    const std::string topMake = "internal fun <A: AnyRef, B: AnyRef> make(a: A, b: B, c: Cell<B>): () -> Int {\n";
    const std::string topHeld = "}\ninternal val held = make<String, Item>(\"x\", Item(1), Cell<Item>(Item(1)))\npublic fun probe(): Int = held()\n";
    const std::string ownerMake =
        "internal class Own<P: AnyRef, Q: AnyRef>(internal val b: P, internal val a: Q) {\n    internal val Int.ofA: Q get() = a\n    internal val Int.ofB: P get() = b\n    internal fun make(c: Cell<P>): () -> Int {\n";
    const std::string ownerHeld = "}\n}\ninternal val held = Own<Item, String>(Item(1), \"x\").make(Cell<Item>(Item(1)))\npublic fun probe(): Int = held()\n";
    struct Shape {
        const char* body;
        const char* wrapped = "";
        bool ownerCaller = false;
    };
    // $S / $T 为来源实参及其类型形参，$P 为来源的大写名，$L 为捕获 x 的闭包；
    // $K 让两侧的函数类型需求一致，避免 make 的特化方式随来源变化而提前触发函数签名拒绝
    const std::vector<Shape> shapes = {
        {"val h = Hold($S)\nval x = h.get(1)\nreturn $L"},
        {"when (val h = Hold($S)) { else -> {\nval x = h.get(1)\nreturn $L} }\n"},
        {"when (val h = Hold($S)) { else -> {\nval x = h.all(1)\nreturn $L} }\n", "std.List"},
        {"for (h in listOf(Hold($S))) {\nval x = h.get(1)\nreturn $L}\nreturn { 7 }\n"},
        {"val pa = arrayOf(Hold(a))\nval pb = arrayOf(Hold(b))\nfor (h in p$S) {\nval x = h.get(1)\nreturn $L}\nreturn { 7 }\n"},
        {"val (h, _) = Duo(Hold($S), 7)\nval x = h.get(1)\nreturn $L"},
        {"for ((h, _) in listOf(Duo(Hold($S), 7))) {\nval x = h.get(1)\nreturn $L}\nreturn { 7 }\n"},
        {"fun local(h: Hold<$T>): () -> Int {\nval x = h.get(1)\nreturn $L}\nreturn local(Hold($S))\n"},
        {"$Kreturn run2(Hold($S)) { h ->\nval x = h.get(1)\nval g = $L\ng\n}\n"},
        {"$Kreturn run2(Duo(Hold($S), 7)) { (h, n) ->\nval x = h.get(1)\nval g = $L\ng\n}\n"},
        {"$Kreturn with2(Hold($S)) {\nval x = get(1)\nval g = $L\ng\n}\n"},
        {"$Kreturn with2(Hold($S)) {\nval x = this.get(1)\nval g = $L\ng\n}\n"},
        {"$Kreturn useTask(Hold($S)) { h ->\nval x = h.get(1)\nval g = $L\ng\n}\n"},
        {"val s: Src<$T> = Sub(b, $S)\nwhen (val h = Hold(s.own)) { else -> {\nval x = h.get(1)\nreturn $L} }\n"},
        {"val ka = object : Src<A> { internal override fun one(): A = a }\nval kb = object : Src<B> { internal override fun one(): B = b }\nval x = Hold(k$S.one()).get(1)\nreturn $L"},
        {"val r: AnyRef = $S\nval ka = r is A\nval kb = r is B\nval x = if (r is $T) r else panic(\"n\")\nreturn $L"},
        {"val r: AnyRef = $S\nval ka = r is A\nval kb = r is B\nwhen (val e = r) { is $T -> {\nval x = e\nreturn $L}\nelse -> return { 7 } }\n"},
        {"val x = $S.orElse($S)\nreturn $L"},
        {"return snap2($S)\n"},
        {"return Shot($S).snap()\n"},
        {"when (val h = Hold($S)) { else -> {\nval x = h.get(1)\nreturn $L} }\n", "", true},
        {"return snap2($S)\n", "", true},
        {"val x = Hold(1.of$P).get(1)\nreturn $L", "", true},
        {"when (val h = Hold(1.of$P)) { else -> {\nval x = h.get(1)\nreturn $L} }\n", "", true},
    };
    auto fill = [](std::string text, const std::string& from, const std::string& to) {
        for (size_t pos = 0; (pos = text.find(from, pos)) != std::string::npos; pos += to.size()) {
            text.replace(pos, from.size(), to);
        }
        return text;
    };
    for (const Shape& shape : shapes) {
        auto build = [&](bool fromA, int ret) {
            std::string body = fill(shape.body, "$L", "{\nval u: AnyRef = x\nval w: AnyRef = b\nc.v = b\n" + std::to_string(ret) + " }\n");
            body = fill(fill(body, "$S", fromA ? "a" : "b"), "$P", fromA ? "A" : "B");
            body = fill(body, "$T", fromA ? "A" : "B");
            body = fill(body, "$K", "val sa: (Hold<A>) -> Int = { h -> 1 }\nval sb: (Hold<B>) -> Int = { h -> 1 }\n");
            return load(decls + (shape.ownerCaller ? ownerMake : topMake) + body + (shape.ownerCaller ? ownerHeld : topHeld));
        };
        auto expected = [&](bool fromA) {
            const std::string param = shape.ownerCaller ? (fromA ? "#tp:O1" : "#tp:O0") : (fromA ? "#tp:F0" : "#tp:F1");
            const std::string type = shape.wrapped[0] == '\0' ? param : std::string(shape.wrapped) + "<" + param + ">";
            return type + ":" + type;
        };
        const ModulePtr oldMod = build(true, 0);
        const ModulePtr otherOrigin = build(false, 0);
        const ModulePtr bodyEdit = build(true, 5);
        YK_ASSERT_EQ(originOfX(*oldMod) + shape.body, expected(true) + shape.body);
        YK_ASSERT_EQ(originOfX(*otherOrigin) + shape.body, expected(false) + shape.body);
        // 捕获键已逐一核对，此处只确认判据据此拒绝；SAM 等形态的外层契约也随来源变化，具体理由不固定
        YK_ASSERT_TRUE(check(oldMod, otherOrigin) != "compatible");
        YK_ASSERT_EQ(check(oldMod, bodyEdit) + shape.body, "compatible" + std::string(shape.body));
    }

    // 单侧键：来源不能证明时为未知，能证明时不得借用同名或同编号的形参
    struct KeyCase {
        const char* source;
        const char* key;
    };
    const std::string cap = "\nreturn { val u = x\n0 }\n}\n";
    const std::vector<KeyCase> keyCases = {
        // 收窄是否生效随实例变化
        {"internal fun <A: AnyRef> make(a: A): () -> Int {\nval x = if (a is Item) a else panic(\"n\")$Cinternal val h = make(Item(1))\n", "#unknown"},
        // 别名目标不得被使用处的同名形参捕获
        {"internal fun <Item: AnyRef> make(a: Item, s: Same): () -> Int {\nval x: Same = s$Cinternal val h = make(\"x\", Item(1))\n", "zz.Item"},
        // 结构体实参中的引用部分被擦除，由其成员得到的具体类型不能充当来源
        {"internal fun <A> make(a: A): () -> Int {\nval x = run2(a.p) { it }$Cinternal val h = make(Sp(Item(1), 2))\n", "#unknown"},
        {"internal fun <A> make(a: A): () -> Int {\nval x = a$Cinternal val h = make<Item?>(null)\n", "#tp:F0"},
        {"internal fun <A> make(a: A): () -> Int {\nval x = if (a != null) a else panic(\"n\")$Cinternal val h = make<Item?>(Item(1))\n", "#tp:F0~"},
        {"internal fun <A> make(a: A): () -> Int {\nval x = if (a !== null) a else panic(\"n\")$Cinternal val h = make<Item?>(Item(1))\n", "#tp:F0!"},
        {"internal fun <A> make(a: A): () -> Int {\nval x = a!!$Cinternal val h = make<Item?>(Item(1))\n", "#tp:F0!"},
        {"internal fun <A: AnyRef> make(a: A?): () -> Int {\nval x = a!!$Cinternal val h = make<Item>(Item(1))\n", "#tp:F0"},
        // 对非空值检查可空目标不改变类型；目标可能可空时结论随实例变化
        {"internal fun <A: AnyRef> make(a: A, r: AnyRef): () -> Int {\nval x = if (r is A?) r else panic(\"n\")$Cinternal val h = make(Item(1), Item(2))\n", "AnyRef"},
        {"internal fun <A> make(a: A, r: AnyRef): () -> Int {\nval x = if (r is A) r else panic(\"n\")$Cinternal val h = make(Item(1), Item(2))\n", "#unknown"},
        // 实参来源未证时，调用结果不得改用推断出的具体类型
        {"internal fun <A: AnyRef> make(a: A): () -> Int {\nval x = run2(if (a is Item) a else panic(\"n\")) { it }$Cinternal val h = make(Item(1))\n", "#unknown"},
        // 赋值收窄与 Lambda 返回值保留可以证明的来源
        {"internal fun <A: AnyRef> make(a: A): () -> Int {\nvar t: A? = null\nt = a\nval x = t$Cinternal val h = make(Item(1))\n", "#tp:F0"},
        {"internal fun <A: AnyRef> make(a: A): () -> Int {\nval x = run { arrayListOf(a).apply { add(a) } }$Cinternal val h = make(Item(1))\n", "std.ArrayList<#tp:F0>"},
        {"internal fun make(o: Shot<Item>?): () -> Int = o?.snap() ?: { 1 }\ninternal val h = make(Shot(Item(1)))\n", "zz.Item"},
        // 非泛型调用方展开 inline 泛型函数后没有任何形参环境
        {"internal fun make(a: Item?): () -> Int = snap2(a)\ninternal val h = make(Item(1))\n", "zz.Item?"},
    };
    for (const KeyCase& kc : keyCases) {
        const std::string key = kc.key;
        YK_ASSERT_EQ(originOfX(*load(decls + fill(kc.source, "$C", cap))) + kc.source, key + ":" + key + kc.source);
    }

    // 登记来源不得改变本实例的类型：t 的声明类型与右值都可空，赋值后仍为 AnyRef?
    YK_ASSERT_EQ(yk_compile_succeeded(compile(decls + "internal fun <T> keep(b: T, r: AnyRef): Int {\nvar t: AnyRef? = null\nt = b\nvar x = t\nx = r\nreturn 1\n}\ninternal val k = keep<Item?>(Item(1), \"s\")\n").get()), 1);
    // 推断字段的类型同样由接收者实参决定，不得借用被调类的同编号形参
    const std::string field = "internal class Two<T: AnyRef, U: AnyRef>(t: T, u: U) { internal val f = when (val h = Hold(u)) { else -> h.get(1) } }\ninternal val two = Two<String, Item>(\"x\", Item(1))\n";
    YK_ASSERT_EQ(yk_compile_succeeded(compile(decls + field + "internal fun read(): Item = two.f\n").get()), 1);
    YK_ASSERT_EQ(yk_compile_succeeded(compile(decls + field + "internal fun read(): String = two.f\n").get()), 0);
    // 继承的默认方法以声明接口的形参书写，实现类的同名形参不得代入
    const std::string dflt = "internal interface Sink<T> { internal fun put(t: T): Int = 1 }\ninternal class Pair2<T, K>(internal val t: T, internal val k: K) : Sink<K>\ninternal val p = Pair2<String, Item>(\"x\", Item(1))\n";
    YK_ASSERT_EQ(yk_compile_succeeded(compile(decls + dflt + "public fun probe(): Int = p.put(Item(3))\n").get()), 1);
    YK_ASSERT_EQ(yk_compile_succeeded(compile(decls + dflt + "public fun probe(): Int = p.put(\"x\")\n").get()), 0);
}

YK_TEST(unproven_body_flag_and_compat_plan) {
    using ModulePtr = std::unique_ptr<YkVmModule, decltype(&ykvm_free_module)>;
    auto load = [](const std::string& src) -> ModulePtr {
        YkCompileOptions opts{};
        opts.module_name = "demo";
        opts.file_path = "Demo.yk";
        opts.source_utf8 = src.data();
        opts.source_len = src.size();
        opts.mode = YK_COMPILE_BYTECODE;
#if defined(_M_ARM64) || defined(__aarch64__)
        opts.arch = YK_ARCH_ARM64;
#else
        opts.arch = YK_ARCH_X64;
#endif
        std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> res(yk_compile(&opts), yk_compile_result_destroy);
        YK_ASSERT_TRUE(res != nullptr && yk_compile_succeeded(res.get()) == 1);
        size_t sz = 0;
        const uint8_t* ptr = yk_compile_output_bytes(res.get(), &sz);
        YK_ASSERT_TRUE(ptr != nullptr && sz > 8u && ptr[4] == YK_YKB_FORMAT_MAJOR && ptr[6] == YK_YKB_FORMAT_MINOR);
        char err[256] = {};
        YkVmModule* mod = ykvm_load_module(ptr, sz, err, sizeof(err));
        YK_ASSERT_TRUE(mod != nullptr);
        return ModulePtr(mod, ykvm_free_module);
    };
    auto checkPlan = [](const ModulePtr& oldMod, const ModulePtr& newMod) -> std::string {
        YkVmCompatPlan plan{};
        char err[512] = {};
        const YkVmCompatStatus st = ykvm_compat_build_plan(oldMod.get(), newMod.get(), nullptr, nullptr, &plan, err, sizeof(err));
        ykvm_compat_free_plan(&plan);
        return st == YK_VM_COMPAT_OK ? "compatible" : std::string(err);
    };
    auto hasUnprovenFlag = [](const YkVmModule& mod, const char* substr) -> bool {
        for (uint32_t i = 0u; i < mod.func_count; ++i) {
            const YkVmFunction& fn = mod.funcs[i];
            if (fn.name != nullptr && std::strstr(fn.name, substr) != nullptr) {
                if ((fn.mig_flags & YK_YKB_FFLAG_UNPROVEN_BODY) != 0u) {
                    return true;
                }
            }
        }
        return false;
    };

    const std::string closV1 = "namespace demo\ninternal class Item(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\n"
                               "internal fun <A: AnyRef, B: AnyRef> make(a: A, b: B, c: Cell<B>): () -> Unit = { val u: AnyRef = a; val w: AnyRef = b; c.v = b }\n"
                               "internal val cell = Cell<Item>(Item(1))\ninternal val held = make<String, Item>(\"x\", Item(1), cell)\npublic fun tag(): Int = 1\n";
    const std::string closV3 = "namespace demo\ninternal class Item(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\n"
                               "internal fun <A: AnyRef, B: AnyRef> make(a: A, b: B, c: Cell<B>): () -> Unit = { val u: AnyRef = a; val w: AnyRef = b; c.v = a }\n"
                               "internal val cell = Cell<Item>(Item(1))\ninternal val held = make<Item, Item>(Item(7), Item(1), cell)\npublic fun tag(): Int = 1\n";
    const std::string closV3Unrelated = "namespace demo\ninternal class Item(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\n"
                                        "internal fun <A: AnyRef, B: AnyRef> make(a: A, b: B, c: Cell<B>): () -> Unit = { val u: AnyRef = a; val w: AnyRef = b; c.v = a }\n"
                                        "internal val cell = Cell<Item>(Item(1))\ninternal val held = make<Item, Item>(Item(7), Item(1), cell)\npublic fun tag(): Int = 2\n";
    const std::string closV3Fixed = "namespace demo\ninternal class Item(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\n"
                                    "internal fun <A: AnyRef, B: AnyRef> make(a: A, b: B, c: Cell<B>): () -> Unit = { val u: AnyRef = a; val w: AnyRef = b; c.v = b }\n"
                                    "internal val cell = Cell<Item>(Item(1))\ninternal val held = make<Item, Item>(Item(7), Item(1), cell)\npublic fun tag(): Int = 3\n";
    const ModulePtr c1 = load(closV1);
    const ModulePtr c3 = load(closV3);
    const ModulePtr c3u = load(closV3Unrelated);
    const ModulePtr c3f = load(closV3Fixed);
    YK_ASSERT_TRUE(!hasUnprovenFlag(*c1, "__lambda_"));
    YK_ASSERT_TRUE(hasUnprovenFlag(*c3, "__lambda_"));
    YK_ASSERT_CONTAINS(checkPlan(c1, c3), "unproven shared generic body update");
    YK_ASSERT_EQ(checkPlan(c3, c3u), "compatible");
    YK_ASSERT_EQ(checkPlan(c3, c3f), "compatible");

    const std::string ifaceV1 = "namespace demo\ninternal interface Job { internal fun run() }\ninternal class Item(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\n"
                                "internal class Worker<A: AnyRef, B: AnyRef>(internal val a: A, internal val b: B, internal val c: Cell<B>) : Job { internal override fun run() { val u: AnyRef = a; val w: AnyRef = b; c.v = b } }\n"
                                "internal val cell = Cell<Item>(Item(1))\ninternal val held: Job = Worker<String, Item>(\"x\", Item(1), cell)\npublic fun tag(): Int = 1\n";
    const std::string ifaceV3 = "namespace demo\ninternal interface Job { internal fun run() }\ninternal class Item(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\n"
                                "internal class Worker<A: AnyRef, B: AnyRef>(internal val a: A, internal val b: B, internal val c: Cell<B>) : Job { internal override fun run() { val u: AnyRef = a; val w: AnyRef = b; c.v = a } }\n"
                                "internal val cell = Cell<Item>(Item(1))\ninternal val held: Job = Worker<Item, Item>(Item(7), Item(1), cell)\npublic fun tag(): Int = 1\n";
    const std::string ifaceV3Unrelated = "namespace demo\ninternal interface Job { internal fun run() }\ninternal class Item(internal val id: Int)\ninternal class Cell<T>(internal var v: T)\n"
                                         "internal class Worker<A: AnyRef, B: AnyRef>(internal val a: A, internal val b: B, internal val c: Cell<B>) : Job { internal override fun run() { val u: AnyRef = a; val w: AnyRef = b; c.v = a } }\n"
                                         "internal val cell = Cell<Item>(Item(1))\ninternal val held: Job = Worker<Item, Item>(Item(7), Item(1), cell)\npublic fun tag(): Int = 2\n";
    const ModulePtr i1 = load(ifaceV1);
    const ModulePtr i3 = load(ifaceV3);
    const ModulePtr i3u = load(ifaceV3Unrelated);
    YK_ASSERT_TRUE(!hasUnprovenFlag(*i1, ".run"));
    YK_ASSERT_TRUE(hasUnprovenFlag(*i3, ".run"));
    YK_ASSERT_CONTAINS(checkPlan(i1, i3), "unproven shared generic body update");
    YK_ASSERT_EQ(checkPlan(i3, i3u), "compatible");

    // 不依赖首个实例、声明次序与形参名字。最后一条边可回到入口，要求仍须沿整个环反传
    auto forwarded = [&](int depth, bool cycle, bool safe, bool reverse) {
        std::string helpers;
        for (int i = 0; i < depth; ++i) {
            std::string body = i + 1 == depth ? "t.v=x" : "hop" + std::to_string(i + 1) + "(t,x,n)";
            if (cycle && i + 1 == depth)
                body += "; if(n>0) { hop0(t,x,n-1) }";
            const auto decl = "fun <Y:AnyRef,X:AnyRef> hop" + std::to_string(i) + "(t:Cell<Y>,x:X,n:Int):Unit { " + body + " }\n";
            helpers = reverse ? decl + helpers : helpers + decl;
        }
        std::string src = ifaceV3;
        src.replace(src.find("c.v = a"), 7, safe ? "hop0(c,b,1)" : "hop0(c,a,1)");
        return load(src + helpers);
    };
    for (bool reverse : {false, true}) {
        auto good = forwarded(3, true, true, reverse);
        auto bad = forwarded(3, true, false, reverse);
        YK_ASSERT_TRUE(hasUnprovenFlag(*good, "hop0"));
        YK_ASSERT_TRUE(!hasUnprovenFlag(*good, ".run"));
        YK_ASSERT_TRUE(hasUnprovenFlag(*bad, ".run"));
        YK_ASSERT_CONTAINS(checkPlan(good, bad), "unproven");
    }
    auto deep = forwarded(32, false, false, false);
    YK_ASSERT_TRUE(hasUnprovenFlag(*deep, ".run"));
}
