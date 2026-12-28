#include "synthetic_bytecode.hpp"

YK_TEST(ykb_version_policy_and_structural_verifier_matrix) {
    yk_vm_install();

    // 编译一份覆盖类、接口、结构体、载荷枚举、闭包、顶层变量、单例与分支跳转的完整 .ykb 样本
    const std::string richSrc = R"YK(
namespace rich_ykb

import std.ffi.*

public interface Tag {
    public fun label(): String
}

public struct PairVal(public val a: Int, public val b: String)

public enum Choice {
    Empty,
    Full(v: PairVal, code: Int),
}

public class Item(public var count: Int, public var text: String) : Tag {
    public override fun label(): String = text + "#" + count.toString()
    public fun toString(): String = "Item(" + label() + ")"
}

object Reg {
    var base: Int = 5
}

var gTotal: Int = 10

public fun main(): Int {
    val it: Tag = Item(Reg.base, "ok")
    val fn = { d: Int -> gTotal + d + it.label().length }
    val c: Choice = Choice.Full(PairVal(3, "p"), 4)
    val bonus = when (c) {
        is Choice.Empty -> 0
        is Choice.Full -> c.v.a + c.code
    }
    return fn(bonus)
}
)YK";

    YkCompileOptions opts{};
    opts.module_name = "rich_ykb";
    opts.file_path = "RichYkb.yk";
    opts.source_utf8 = richSrc.data();
    opts.source_len = richSrc.size();
    opts.mode = YK_COMPILE_BYTECODE;
    opts.arch = YK_ARCH_X64;
    std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> compRes(yk_compile(&opts), yk_compile_result_destroy);
    YK_ASSERT_TRUE(compRes && yk_compile_succeeded(compRes.get()));
    size_t richSz = 0;
    const uint8_t* richPtr = yk_compile_output_bytes(compRes.get(), &richSz);
    std::vector<uint8_t> richYkb(richPtr, richPtr + richSz);
    YK_ASSERT_TRUE(richYkb.size() > 128u);

    auto expectBadBytecode = [&](const std::vector<uint8_t>& bytes, const char* substr = nullptr) {
        char errBuf[256] = {0};
        YkVmModule* m = ykvm_load_module(bytes.data(), bytes.size(), errBuf, sizeof(errBuf));
        YK_ASSERT_TRUE(m == nullptr);
        YK_ASSERT_TRUE(errBuf[0] != '\0');
        if (substr != nullptr) {
            YK_ASSERT_CONTAINS(std::string(errBuf), substr);
        }
        std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
        yk_space_register_std_natives(sp.get());
        YK_ASSERT_EQ(yk_space_load_module(sp.get(), bytes.data(), bytes.size(), nullptr, 0u),
                     (bytes.size() >= 4u && bytes[0] == 0x0Du && bytes[1] == 0x00u && bytes[2] == 0x07u && bytes[3] == 0x21u) ? YK_ERR_BAD_BYTECODE : YK_ERR_BAD_MODULE);
    };

    // 1. 版本号规则（B8-11）：错误魔数、历史主版本、未来主版本及更高次版本均在头部拒绝并提示重编
    {
        auto badMagic = richYkb;
        badMagic[0] = 0xAAu;
        expectBadBytecode(badMagic, "magic");

        auto ver017 = richYkb;
        ver017[4] = 0u;
        ver017[5] = 0u;
        ver017[6] = 17u;
        ver017[7] = 0u;
        expectBadBytecode(ver017, "rebuild");

        auto ver13 = richYkb;
        ver13[4] = 1u;
        ver13[5] = 0u;
        ver13[6] = 3u;
        ver13[7] = 0u;
        expectBadBytecode(ver13, "1.3");

        auto ver14 = richYkb;
        ver14[4] = 1u;
        ver14[5] = 0u;
        ver14[6] = 4u;
        ver14[7] = 0u;
        expectBadBytecode(ver14, "1.4");

        auto ver20 = richYkb;
        ver20[4] = 2u;
        ver20[5] = 0u;
        ver20[6] = 0u;
        ver20[7] = 0u;
        expectBadBytecode(ver20, "2.0");

        auto ver21 = richYkb;
        ver21[4] = 2u;
        ver21[5] = 0u;
        ver21[6] = 1u;
        ver21[7] = 0u;
        expectBadBytecode(ver21, "2.1");

        auto ver30 = richYkb;
        ver30[4] = 3u;
        ver30[5] = 0u;
        ver30[6] = 0u;
        ver30[7] = 0u;
        expectBadBytecode(ver30, "3.0");

        auto ver40 = richYkb;
        ver40[4] = 4u;
        ver40[5] = 0u;
        ver40[6] = 0u;
        ver40[7] = 0u;
        expectBadBytecode(ver40, "4.0");

        auto ver50 = richYkb;
        ver50[4] = 5u;
        ver50[5] = 0u;
        ver50[6] = 0u;
        ver50[7] = 0u;
        expectBadBytecode(ver50, "5.0");

        auto ver60 = richYkb;
        ver60[4] = 6u;
        ver60[5] = 0u;
        ver60[6] = 0u;
        ver60[7] = 0u;
        expectBadBytecode(ver60, "6.0");

        auto ver70 = richYkb;
        ver70[4] = 7u;
        ver70[5] = 0u;
        ver70[6] = 0u;
        ver70[7] = 0u;
        expectBadBytecode(ver70, "7.0");

        auto ver80 = richYkb;
        ver80[4] = 8u;
        ver80[5] = 0u;
        ver80[6] = 0u;
        ver80[7] = 0u;
        expectBadBytecode(ver80, "8.0");

        auto ver90 = richYkb;
        ver90[4] = 9u;
        ver90[5] = 0u;
        ver90[6] = 0u;
        ver90[7] = 0u;
        expectBadBytecode(ver90, "9.0");

        auto ver140 = richYkb;
        ver140[4] = 14u;
        ver140[5] = 0u;
        ver140[6] = 0u;
        ver140[7] = 0u;
        expectBadBytecode(ver140, "14.0");

        auto ver1399 = richYkb;
        ver1399[4] = 13u;
        ver1399[5] = 0u;
        ver1399[6] = 99u;
        ver1399[7] = 0u;
        expectBadBytecode(ver1399, "13.99");
    }

    // 2. 任意每 16 字节边界以及头尾逐字节截断：零崩溃、零泄漏、全部返回 YK_ERR_BAD_BYTECODE
    for (size_t cut = 0u; cut < richYkb.size(); cut += 16u) {
        std::vector<uint8_t> tr(richYkb.begin(), richYkb.begin() + static_cast<std::ptrdiff_t>(cut));
        char errBuf[256] = {0};
        YkVmModule* m = ykvm_load_module(tr.data(), tr.size(), errBuf, sizeof(errBuf));
        YK_ASSERT_TRUE(m == nullptr);
        YK_ASSERT_TRUE(errBuf[0] != '\0');
    }
    for (size_t cut = 1u; cut < std::min<size_t>(48u, richYkb.size()); ++cut) {
        std::vector<uint8_t> tr(richYkb.begin(), richYkb.begin() + static_cast<std::ptrdiff_t>(cut));
        char errBuf[256] = {0};
        YkVmModule* m = ykvm_load_module(tr.data(), tr.size(), errBuf, sizeof(errBuf));
        YK_ASSERT_TRUE(m == nullptr);
    }
    for (size_t cut = richYkb.size() - 64u; cut < richYkb.size(); ++cut) {
        std::vector<uint8_t> tr(richYkb.begin(), richYkb.begin() + static_cast<std::ptrdiff_t>(cut));
        char errBuf[256] = {0};
        YkVmModule* m = ykvm_load_module(tr.data(), tr.size(), errBuf, sizeof(errBuf));
        YK_ASSERT_TRUE(m == nullptr);
    }
    // 尾部冗余脏字节也必须拒绝
    {
        auto trailing = richYkb;
        trailing.push_back(0x00u);
        expectBadBytecode(trailing, "trailing bytes");
    }

    // 3. 合成线格式基准自检（确保未篡改的基线样本合法通过，随后逐项单点注入破坏确保精准命中校验分支）
    {
        SwapSyntheticSpec base;
        // 同时验证常量池中含内嵌 NUL 的字符串字面量在运行时常量中仍然合法
        base.const1Bytes = std::string("a\0b", 3u);
        auto okBytes = buildSwapSyntheticYkb(base);
        char errBuf[256] = {0};
        YkVmModule* okMod = ykvm_load_module(okBytes.data(), okBytes.size(), errBuf, sizeof(errBuf));
        YK_ASSERT_TRUE(okMod != nullptr);
        YK_ASSERT_EQ(okMod->consts[1].str_len, 3u);
        ykvm_free_module(okMod);
    }

    auto expectSpecRejected = [&](const SwapSyntheticSpec& sp, const char* substr = nullptr) { expectBadBytecode(buildSwapSyntheticYkb(sp), substr); };

    // 3a. 字符串长度越界、非法 UTF-8、元数据字符串含内嵌 NUL、节计数溢出
    {
        SwapSyntheticSpec s;
        s.rawModNameLenOverride = 0x7FFFFFFFu;
        expectSpecRejected(s);
    }
    {
        SwapSyntheticSpec s;
        s.rawBadUtf8ModName = true;
        expectSpecRejected(s, "module name");
    }
    {
        SwapSyntheticSpec s;
        s.rawEmbeddedNulModName = true;
        expectSpecRejected(s, "module name");
    }
    for (int which = 0; which < 7; ++which) {
        SwapSyntheticSpec s;
        if (which == 0)
            s.overflowFileCount = 0x40000000u;
        if (which == 1)
            s.overflowTypeCount = 0x40000000u;
        if (which == 2)
            s.overflowConstCount = 0x40000000u;
        if (which == 3)
            s.overflowGlobalCount = 0x40000000u;
        if (which == 4)
            s.overflowFuncCount = 0x40000000u;
        if (which == 5)
            s.overflowInsnCount = 0x40000000u;
        if (which == 6)
            s.overflowDepCount = 0x40000000u;
        expectSpecRejected(s);
    }

    // 3b. 非 2 的整数次幂对齐、越界 ref_offset、越界表索引（type/func/global/singleton/import/call_sig）
    {
        SwapSyntheticSpec s;
        s.structAlign = 3u;
        expectSpecRejected(s, "alignment");
    }
    {
        SwapSyntheticSpec s;
        s.classHeapAlign = 6u;
        expectSpecRejected(s, "alignment");
    }
    {
        SwapSyntheticSpec s;
        s.global0ExplicitAlign = 5u;
        expectSpecRejected(s, "alignment");
    }
    {
        SwapSyntheticSpec s;
        s.structRefOffset = 4u; // 4 + 8 > 8
        expectSpecRejected(s, "ref_offset");
    }
    {
        SwapSyntheticSpec s;
        s.classRefOffset = 4u; // 位于 YkObjHeader 内部
        expectSpecRejected(s, "ref_offset");
    }
    {
        SwapSyntheticSpec s;
        s.structFieldTypeIdx = 99u;
        expectSpecRejected(s, "type_idx");
    }
    {
        SwapSyntheticSpec s;
        s.global0TypeIdx = 99u;
        expectSpecRejected(s, "global metadata");
    }
    {
        SwapSyntheticSpec s;
        s.initFuncIdx = 99;
        expectSpecRejected(s, "entry function index");
    }
    {
        SwapSyntheticSpec s;
        s.mainFuncIdx = 99;
        expectSpecRejected(s, "entry function index");
    }
    {
        SwapSyntheticSpec s;
        s.itableMethodFuncIdx = 99u;
        expectSpecRejected(s, "itable func index");
    }
    {
        SwapSyntheticSpec s;
        s.baseVtableToStrFuncIdx = 99u;
        expectSpecRejected(s, "base vtable func index");
    }
    {
        SwapSyntheticSpec s;
        s.singletonInitFuncIdx = 99u;
        expectSpecRejected(s, "singleton");
    }
    {
        SwapSyntheticSpec s;
        s.callSigParamTypeIdx = 99u;
        expectSpecRejected(s, "call signature");
    }
    {
        SwapSyntheticSpec s;
        s.importCallSigIdx = 99u;
        expectSpecRejected(s, "import function");
    }

    // 3c. 逐指令校验器矩阵：未知操作码、越界寄存器、连续调用参数窗越界、越界跳转 PC、越界表下标
    auto expectInsnsRejected = [&](std::vector<uint64_t> insns, const char* substr = nullptr, uint16_t regCnt = 8u) {
        SwapSyntheticSpec s;
        s.fnRegCount = regCnt;
        s.fnInsns = std::move(insns);
        expectSpecRejected(s, substr);
    };

    // 未知操作码 0xFF 与越界操作码
    expectInsnsRejected({yk_encode_insn_abc(0xFFu, 0u, 0u, 0u, 0u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "unknown opcode");
    expectInsnsRejected({yk_encode_insn_abc(static_cast<uint8_t>(YK_OP_COMPOSE_CONTEXT + 1u), 0u, 0u, 0u, 0u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "unknown opcode");
    // 缺失上下文、非上下文局部槽和孤立的数组绑定均不能通过装载
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_CLASS_ALLOC_CONTEXT, 0u, 0u, 4u, 0u)}, "invalid class allocation context");
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_BIND_ARRAY_CONTEXT, 0u, 0u, 1u, 0u)}, "array context must follow allocation");
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_PROJECT_CONTEXT, 0u, 0u, 1u, 0u)}, "invalid context projection");
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_OWNER_CONTEXT, 0u, 0u, 1u, 4u)}, "invalid context projection");
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_COMPOSE_CONTEXT, 65u, 0u, 4u, 0u)}, "invalid type composition");

    // 对象守卫与构造边界指令（.ykb 3.0）：寄存器须为引用 / 类对象，守卫种类与诊断标签常量须合法
    expectInsnsRejected({yk_encode_insn_aimm(YK_OP_OBJ_GUARD, YK_OBJ_GUARD_MEMBER, 0u, YK_OBJ_GUARD_NO_LABEL), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "obj_guard");
    expectInsnsRejected({yk_encode_insn_aimm(YK_OP_OBJ_GUARD, 3u, 4u, YK_OBJ_GUARD_NO_LABEL), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "obj_guard");
    expectInsnsRejected({yk_encode_insn_aimm(YK_OP_OBJ_GUARD, YK_OBJ_GUARD_MEMBER, 4u, 0u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "obj_guard");
    expectInsnsRejected({yk_encode_insn_aimm(YK_OP_OBJ_GUARD, YK_OBJ_GUARD_FIELD, 4u, 99u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "obj_guard");
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_CTOR_ENTER, 0u, 2u, 0u, 0u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "ctor_enter");

    // 寄存器 a / b / c >= reg_count
    expectInsnsRejected({yk_encode_insn_aimm(YK_OP_CONST_POOL, 0u, 8u, 0u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "constant pool");
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_ADD, YK_STY_I32, 0u, 8u, 0u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "register");
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_ADD, YK_STY_I32, 0u, 0u, 8u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "register");

    // 连续实参寄存器窗口越界（CALL / VCALL / CALL_CLOSURE / CALL_IMPORT / RAW_ARRAY_COPY / STR_DECODE_NEXT）
    {
        // 让被调函数 1 拥有 2 个形参，而从 reg 7 发起 CALL（7 + 2 > 8）
        SwapSyntheticSpec s;
        s.fn1ParamCount = 2u;
        s.fnRegCount = 8u;
        s.fnInsns = {yk_encode_insn_abc(YK_OP_CALL, 0u, 0u, 7u, 1u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)};
        expectSpecRejected(s, "register window");
    }
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_VCALL, 1u, 0u, 6u, 0u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "vcall"); // 6 + 1 + 2 = 9 > 8
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_CALL_CLOSURE, 1u, 0u, 7u, 0u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "call_closure"); // 7 + 1 + 1 = 9 > 8
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_CALL_IMPORT, 1u, 0u, 8u, 0u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "call_import");
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_RAW_ARRAY_COPY, 0u, 4u, 0u, 0u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "raw_array_copy"); // 4 + 5 = 9 > 8
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_STR_DECODE_NEXT, 0u, 0u, 2u, 7u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "decode_next"); // 7 + 2 = 9 > 8

    // 越界 JMP / BR_FALSE 目标 PC
    expectInsnsRejected({yk_encode_insn_aimm(YK_OP_JMP, 0u, 0u, 2u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "jump target");
    expectInsnsRejected({yk_encode_insn_aimm(YK_OP_BR_FALSE, 0u, 0u, 99u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "branch target");

    // 越界常量池、全局槽、函数、单例、导入、虚分派签名、回调签名、类型与字段下标
    expectInsnsRejected({yk_encode_insn_aimm(YK_OP_CONST_POOL, 0u, 0u, 99u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "constant pool");
    expectInsnsRejected({yk_encode_insn_aimm(YK_OP_CONST_POOL, 1u, 2u, 0u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "constant pool"); // const 0 是数值而非字符串
    expectInsnsRejected({yk_encode_insn_aimm(YK_OP_LOAD_GLOBAL, YK_STY_I32, 0u, 5u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "load_global");
    expectInsnsRejected({yk_encode_insn_aimm(YK_OP_STORE_GLOBAL, YK_STY_I32, 0u, 5u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "store_global");
    expectInsnsRejected({yk_encode_insn_aimm(YK_OP_GLOBAL_IS_READY, 0u, 7u, 5u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "global_is_ready");
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_CALL, 0u, 0u, 0u, 99u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "call target");
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_CLOSURE_NEW, 0u, 5u, 0u, 99u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "closure_new");
    expectInsnsRejected({yk_encode_insn_aimm(YK_OP_GET_SINGLETON, 0u, 4u, 99u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "get_singleton");
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_CALL_IMPORT, 0u, 0u, 0u, 99u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "call_import");
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_VCALL, 1u, 0u, 0u, 99u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "vcall");
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_CALLBACK_ALLOC, 0u, 7u, 5u, 99u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "callback_alloc");
    expectInsnsRejected({yk_encode_insn_aimm(YK_OP_CLASS_ALLOC, 0u, 4u, 99u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "class_alloc");
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_RAW_ARRAY_NEW, 0u, 6u, 0u, 99u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "raw_array_new");
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_MOV, YK_STY_AGG, 3u, 3u, 99u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "aggregate mov");
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_FIELD_GET, YK_STY_STR, 2u, 3u, 5u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "field index");
    expectInsnsRejected({yk_encode_insn_abc(YK_OP_CLASS_FIELD_GET, YK_STY_STR, 2u, 4u, 5u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)}, "field index");

    // 目标需有环境槽且签名结构与参数数量、挂起能力一致。接收者占首个用户参数
    {
        SwapSyntheticSpec sEmpty;
        sEmpty.fnInsns = {yk_encode_insn_abc(YK_OP_CLOSURE_NEW, 0u, 5u, 0u, 1u), yk_encode_insn_aimm(YK_OP_CONST_POOL, 0u, 0u, 0u), yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u)};
        expectSpecRejected(sEmpty, "closure_type_sig");

        SwapSyntheticSpec s = sEmpty;
        s.fn1ClosureSig = "Fn()->wire_probe.C";
        expectSpecRejected(s, "closure_type_sig");
        s.fn1ParamCount = 1u;
        for (const char* bad : {"Int->Int", "Fn()->Fn(,)->Int", "ReceiverFn()->wire_probe.C", "Fn(Int)->wire_probe.C", "SuspendFn()->wire_probe.C"}) {
            s.fn1ClosureSig = bad;
            expectSpecRejected(s, "closure_type_sig");
        }
        for (bool receiver : {false, true}) {
            s.fn1ClosureSig = receiver ? "ReceiverFn(Int)->wire_probe.C" : "Fn()->wire_probe.C";
            s.fn1ParamCount = receiver ? 2u : 1u;
            auto goodBytes = buildSwapSyntheticYkb(s);
            char errBuf[256] = {0};
            YkVmModule* goodMod = ykvm_load_module(goodBytes.data(), goodBytes.size(), errBuf, sizeof(errBuf));
            YK_ASSERT_TRUE(goodMod != nullptr);
            ykvm_free_module(goodMod);
        }
    }
}

YK_TEST(proven_shared_generic_transition_and_split_dispatch_rejection) {
    yk_vm_install();

    TempDirGuard tmp("proven");
    fs::path binDir = fs::path(YK_DEFAULT_BIN_DIR);
    fs::path yaniExe = binDir / "yani.exe";

    auto readAllBytes = [](const fs::path& p) {
        std::ifstream ifs(p, std::ios::binary);
        YK_ASSERT_TRUE(static_cast<bool>(ifs));
        return std::vector<uint8_t>((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    };

    // 1. 验证内部桥接 ykrt_space_hot_replace_modules_proven 五元组仅在单次事务放行经证明的共享泛型体变更，绝不作持久开关，也绝不绕过 sig_hash
    {
        const std::string libV1 = R"(
namespace p_lib

public var callHits: Int = 0

public fun <T> chooseShared(first: T, second: T): T {
    callHits += 1
    return first
}

public fun readHits(): Int = callHits
)";
        const std::string libV2 = R"(
namespace p_lib

public var callHits: Int = 0

public fun <T> chooseShared(first: T, second: T): T {
    callHits += 10
    val picked = first
    return picked
}

public fun readHits(): Int = callHits
)";
        const std::string libV2HelperEdit = R"(
namespace p_lib

public var callHits: Int = 0

public fun <T> chooseShared(first: T, second: T): T {
    callHits += 10
    val picked = first
    return picked
}

public fun readHits(): Int = callHits + 1000
)";
        const std::string libV3ChangedAgain = R"(
namespace p_lib

public var callHits: Int = 0

public fun <T> chooseShared(first: T, second: T): T {
    callHits += 100
    return second
}

public fun readHits(): Int = callHits
)";
        const std::string appSrc = R"(
namespace p_app

import p_lib.*

public fun runApp(): String {
    val s = chooseShared<String>("alpha", "beta")
    return s + ":" + readHits().toString()
}
)";

        writeLfFile(tmp.dir / "p_lib/yaniko.module.yaml", "name: p_lib\n");
        writeLfFile(tmp.dir / "p_lib/src/Lib.yk", libV1);
        writeLfFile(tmp.dir / "p_app/yaniko.module.yaml", "name: p_app\ndependencies:\n  p_lib:\n    path: ../p_lib\n");
        writeLfFile(tmp.dir / "p_app/src/App.yk", appSrc);

        fs::path outV1 = tmp.dir / "out_v1";
        YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + (tmp.dir / "p_app").wstring() + L"\" --out \"" + outV1.wstring() + L"\"").exitCode, 0);
        auto lib1Bytes = readAllBytes(outV1 / "p_lib.ykb");
        auto app1Bytes = readAllBytes(outV1 / "p_app.ykb");

        writeLfFile(tmp.dir / "p_lib/src/Lib.yk", libV2);
        fs::path outV2 = tmp.dir / "out_v2";
        YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + (tmp.dir / "p_lib").wstring() + L"\" --out \"" + outV2.wstring() + L"\"").exitCode, 0);
        auto lib2Bytes = readAllBytes(outV2 / "p_lib.ykb");

        writeLfFile(tmp.dir / "p_lib/src/Lib.yk", libV2HelperEdit);
        fs::path outV2b = tmp.dir / "out_v2b";
        YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + (tmp.dir / "p_lib").wstring() + L"\" --out \"" + outV2b.wstring() + L"\"").exitCode, 0);
        auto lib2bBytes = readAllBytes(outV2b / "p_lib.ykb");

        writeLfFile(tmp.dir / "p_lib/src/Lib.yk", libV3ChangedAgain);
        fs::path outV3 = tmp.dir / "out_v3";
        YK_ASSERT_EQ(runCmdCapture(L"\"" + yaniExe.wstring() + L"\" build --bytecode \"" + (tmp.dir / "p_lib").wstring() + L"\" --out \"" + outV3.wstring() + L"\"").exitCode, 0);
        auto lib3Bytes = readAllBytes(outV3 / "p_lib.ykb");

        // 从已解析模块中提取 chooseShared 的精确 body_key 与新旧指纹
        char err[256] = {0};
        YkVmModule* m1 = ykvm_load_module(lib1Bytes.data(), lib1Bytes.size(), err, sizeof(err));
        YkVmModule* m2 = ykvm_load_module(lib2Bytes.data(), lib2Bytes.size(), err, sizeof(err));
        YK_ASSERT_TRUE(m1 != nullptr && m2 != nullptr);
        YK_ASSERT_EQ(m1->export_body_contract_count, 1u);
        YK_ASSERT_EQ(m2->export_body_contract_count, 1u);
        std::string bodyKey = m1->export_body_contracts[0].key;
        uint64_t h1 = m1->export_body_contracts[0].hash;
        uint64_t h2 = m2->export_body_contracts[0].hash;
        YK_ASSERT_TRUE(h1 != h2);
        ykvm_free_module(m1);
        ykvm_free_module(m2);

        for (int gcStress : {0, 1}) {
            std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
            yk_space_set_gc_stress(sp.get(), gcStress);
            yk_space_register_std_natives(sp.get());
            YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
            YK_ASSERT_EQ(yk_space_load_module(sp.get(), lib1Bytes.data(), lib1Bytes.size(), nullptr, 0u), YK_OK);
            YK_ASSERT_EQ(yk_space_load_module(sp.get(), app1Bytes.data(), app1Bytes.size(), nullptr, 0u), YK_OK);

            YkString* r1 = nullptr;
            YK_ASSERT_EQ(callExport0(sp.get(), "p_app", "runApp", "String", &r1), YK_OK);
            YK_ASSERT_EQ(std::string(yk_string_data(r1), yk_string_len(r1)), "alpha:1");

            // 公开 API 不传证明五元组时，严格拒绝函数体契约漂移
            YK_ASSERT_EQ(yk_space_hot_replace_module(sp.get(), lib2Bytes.data(), lib2Bytes.size()), YK_ERR_BAD_MODULE);
            YK_ASSERT_CONTAINS(std::string(yk_space_last_error(sp.get())), "body fingerprint mismatch");

            // 错误的 expected_old_hash 或错误的 importer_module 同样拒绝
            YkBytecodePatch patch2{lib2Bytes.data(), lib2Bytes.size()};
            YkProvenBodyTransition badOld{"p_app", "p_lib", bodyKey.c_str(), h1 ^ 1ULL, h2};
            YK_ASSERT_EQ(ykrt_space_hot_replace_modules_proven(sp.get(), &patch2, 1u, &badOld, 1u), YK_ERR_BAD_MODULE);
            YkProvenBodyTransition badImp{"other_app", "p_lib", bodyKey.c_str(), h1, h2};
            YK_ASSERT_EQ(ykrt_space_hot_replace_modules_proven(sp.get(), &patch2, 1u, &badImp, 1u), YK_ERR_BAD_MODULE);

            // 提交精确匹配的五元组后放行单次事务，且 callHits 顶层状态保留（1 + 10 = 11）
            YkProvenBodyTransition goodTr{"p_app", "p_lib", bodyKey.c_str(), h1, h2};
            YK_ASSERT_EQ(ykrt_space_hot_replace_modules_proven(sp.get(), &patch2, 1u, &goodTr, 1u), YK_OK);
            YkString* r2 = nullptr;
            YK_ASSERT_EQ(callExport0(sp.get(), "p_app", "runApp", "String", &r2), YK_OK);
            YK_ASSERT_EQ(std::string(yk_string_data(r2), yk_string_len(r2)), "alpha:11");

            // 后续仅修改非泛型辅助函数（chooseShared 保持 h2 不变）可通过公开 API 正常热替换
            YK_ASSERT_EQ(yk_space_hot_replace_module(sp.get(), lib2bBytes.data(), lib2bBytes.size()), YK_OK);
            YkString* r2b = nullptr;
            YK_ASSERT_EQ(callExport0(sp.get(), "p_app", "runApp", "String", &r2b), YK_OK);
            YK_ASSERT_EQ(std::string(yk_string_data(r2b), yk_string_len(r2b)), "alpha:1021");

            // 后续再次改动 chooseShared（h2 -> h3）而无新证明时必须再次拒绝，证明五元组绝非持久白名单开关
            YK_ASSERT_EQ(yk_space_hot_replace_module(sp.get(), lib3Bytes.data(), lib3Bytes.size()), YK_ERR_BAD_MODULE);
            YkString* rStill2b = nullptr;
            YK_ASSERT_EQ(callExport0(sp.get(), "p_app", "runApp", "String", &rStill2b), YK_OK);
            YK_ASSERT_EQ(std::string(yk_string_data(rStill2b), yk_string_len(rStill2b)), "alpha:1031");
        }
    }

    // 2. 验证 多描述符泛型实例的 equality_key 改变或共享/特化分派描述符拆分改变时被保守拒绝且不破坏 v1 状态
    {
        const std::string eqV1 = R"(
namespace eq_mod

fun eqTagA(x: String): Int = 10
fun eqTagA(x: AnyRef): Int = 20

public class SplitBox<T>(public val v: T) {
    public fun equals(other: SplitBox<T>): Boolean = eqTagA(v) == eqTagA(other.v)
}

var liveA: AnyRef? = null
var liveB: AnyRef? = null

public fun setupBoxes() {
    liveA = SplitBox<String>("hello")
    liveB = SplitBox<String>("world")
}

public fun checkBoxesEqual(): Boolean = (liveA == liveB)
)";
        const std::string eqV2ChangedKey = R"(
namespace eq_mod

fun eqTagB(x: String): Int = 10
fun eqTagB(x: AnyRef): Int = 99

public class SplitBox<T>(public val v: T) {
    public fun equals(other: SplitBox<T>): Boolean = eqTagB(v) == eqTagB(other.v)
}

var liveA: AnyRef? = null
var liveB: AnyRef? = null

public fun setupBoxes() {
    liveA = SplitBox<String>("hello")
    liveB = SplitBox<String>("world")
}

public fun checkBoxesEqual(): Boolean = (liveA == liveB)
)";
        const std::string sharedV1 = R"(
namespace eq_mod

public class MorphBox<T>(public val v: T)

var heldShared: AnyRef? = null
var heldErase: AnyRef? = null

public fun initShared() {
    heldShared = MorphBox<String>("s")
    heldErase = MorphBox<AnyRef>("a")
}

public fun isHeldMorph(): Boolean = (heldShared != null && heldErase != null)
)";
        const std::string splitV2FromShared = R"(
namespace eq_mod

fun morphKind(x: String): String = "str:" + x
fun morphKind(x: AnyRef): String = "any"

public class MorphBox<T>(public val v: T) {
    public fun toString(): String = morphKind(v)
}

var heldShared: AnyRef? = null
var heldErase: AnyRef? = null

public fun initShared() {
    heldShared = MorphBox<String>("s")
    heldErase = MorphBox<AnyRef>("a")
}

public fun isHeldMorph(): Boolean = (heldShared != null && heldErase != null)
)";

        auto compileSingle = [](const std::string& src) {
            YkCompileOptions co{};
            co.module_name = "eq_mod";
            co.file_path = "EqMod.yk";
            co.source_utf8 = src.data();
            co.source_len = src.size();
            co.mode = YK_COMPILE_BYTECODE;
            co.arch = YK_ARCH_X64;
            std::unique_ptr<YkCompileResult, decltype(&yk_compile_result_destroy)> r(yk_compile(&co), yk_compile_result_destroy);
            YK_ASSERT_TRUE(r && yk_compile_succeeded(r.get()));
            size_t sz = 0;
            const uint8_t* p = yk_compile_output_bytes(r.get(), &sz);
            return std::vector<uint8_t>(p, p + sz);
        };

        auto bEq1 = compileSingle(eqV1);
        auto bEq2 = compileSingle(eqV2ChangedKey);
        {
            std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
            yk_space_register_std_natives(sp.get());
            YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
            YK_ASSERT_EQ(yk_space_load_module(sp.get(), bEq1.data(), bEq1.size(), nullptr, 0u), YK_OK);
            YK_ASSERT_EQ(callExport0(sp.get(), "eq_mod", "setupBoxes", "Unit", nullptr), YK_OK);
            uint8_t eqOut = 0u;
            YK_ASSERT_EQ(callExport0(sp.get(), "eq_mod", "checkBoxesEqual", "Boolean", &eqOut), YK_OK);
            YK_ASSERT_EQ(eqOut, 1u);

            // SplitBox$String 的 equality_key 改变必须被拒绝，且既有实例保持正常
            YK_ASSERT_EQ(yk_space_hot_replace_module(sp.get(), bEq2.data(), bEq2.size()), YK_ERR_BAD_MODULE);
            eqOut = 0u;
            YK_ASSERT_EQ(callExport0(sp.get(), "eq_mod", "checkBoxesEqual", "Boolean", &eqOut), YK_OK);
            YK_ASSERT_EQ(eqOut, 1u);
        }

        auto bSh1 = compileSingle(sharedV1);
        auto bSh2 = compileSingle(splitV2FromShared);
        {
            std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> sp(yk_space_create(), yk_space_destroy);
            yk_space_register_std_natives(sp.get());
            YK_ASSERT_EQ(yk_space_load_module_file(sp.get(), YK_STD_YKB_PATH, nullptr, 0u), YK_OK);
            YK_ASSERT_EQ(yk_space_load_module(sp.get(), bSh1.data(), bSh1.size(), nullptr, 0u), YK_OK);
            YK_ASSERT_EQ(callExport0(sp.get(), "eq_mod", "initShared", "Unit", nullptr), YK_OK);

            // 既有存活共享实例 MorphBox$AnyRef 在 v2 中新拆出 MorphBox$String 分派描述符时必须被拒绝
            YK_ASSERT_EQ(yk_space_hot_replace_module(sp.get(), bSh2.data(), bSh2.size()), YK_ERR_BAD_MODULE);
            uint8_t stillOk = 0u;
            YK_ASSERT_EQ(callExport0(sp.get(), "eq_mod", "isHeldMorph", "Boolean", &stillOk), YK_OK);
            YK_ASSERT_EQ(stillOk, 1u);
        }
    }
}
