#pragma once

#include "module_support.hpp"

namespace {

struct SwapWireBuf {
    std::vector<uint8_t> b;

    void u8(uint8_t v) {
        b.push_back(v);
    }
    void u16(uint16_t v) {
        b.push_back(static_cast<uint8_t>(v & 0xFFu));
        b.push_back(static_cast<uint8_t>((v >> 8u) & 0xFFu));
    }
    void u32(uint32_t v) {
        for (unsigned s = 0; s < 32u; s += 8u) {
            b.push_back(static_cast<uint8_t>((v >> s) & 0xFFu));
        }
    }
    void i32(int32_t v) {
        u32(static_cast<uint32_t>(v));
    }
    void u64(uint64_t v) {
        for (unsigned s = 0; s < 64u; s += 8u) {
            b.push_back(static_cast<uint8_t>((v >> s) & 0xFFu));
        }
    }
    void str(const std::string& s) {
        u32(static_cast<uint32_t>(s.size()));
        b.insert(b.end(), s.begin(), s.end());
    }
    void rawBytes(const uint8_t* p, size_t n) {
        u32(static_cast<uint32_t>(n));
        b.insert(b.end(), p, p + n);
    }
};

struct SwapSyntheticSpec {
    uint32_t magic = 0x2107000Du;
    uint16_t major = YK_YKB_FORMAT_MAJOR;
    uint16_t minor = YK_YKB_FORMAT_MINOR;
    std::string modName = "wire_probe";
    bool rawBadUtf8ModName = false;
    bool rawEmbeddedNulModName = false;
    uint32_t rawModNameLenOverride = 0u;
    uint32_t overflowFileCount = 0u;
    uint32_t overflowTypeCount = 0u;
    uint32_t overflowConstCount = 0u;
    uint32_t overflowGlobalCount = 0u;
    uint32_t overflowFuncCount = 0u;
    uint32_t overflowInsnCount = 0u;
    uint32_t overflowDepCount = 0u;

    uint32_t structAlign = 8u;
    uint32_t classHeapAlign = 8u;
    uint32_t classHeapSize = 24u;
    uint32_t structRefOffset = 0u;
    uint32_t classRefOffset = 16u;
    uint32_t structFieldTypeIdx = 2u;
    uint32_t itableMethodFuncIdx = 0u;
    uint32_t baseVtableToStrFuncIdx = UINT32_MAX;

    uint8_t const0Kind = 0u;
    uint8_t const1Kind = 1u;
    std::string const1Bytes = "ok";

    uint32_t global0TypeIdx = 1u;
    uint32_t global0ExplicitAlign = 4u;

    int32_t initFuncIdx = -1;
    int32_t mainFuncIdx = 0;

    uint32_t fnRetTypeIdx = 1u;
    uint16_t fnParamCount = 0u;
    uint16_t fn1ParamCount = 0u;
    uint16_t fnRegCount = 8u;
    std::string fn0ClosureSig;
    std::string fn1ClosureSig;
    std::vector<uint32_t> fnLocalTypes = {1u, 1u, 2u, 3u, 4u, 5u, 6u, 7u};
    std::vector<uint64_t> fnInsns;

    uint32_t singletonInitFuncIdx = 1u;
    uint32_t callSigRetTypeIdx = 1u;
    uint32_t callSigParamTypeIdx = 1u;
    uint8_t callSigSuspend = 0u;
    uint32_t importCallSigIdx = 0u;
    bool emitAmbiguousHostExports = false;
};

inline std::vector<uint8_t> buildSwapSyntheticYkb(const SwapSyntheticSpec& sp) {
    SwapWireBuf w;
    w.u32(sp.magic);
    w.u16(sp.major);
    w.u16(sp.minor);

    if (sp.rawModNameLenOverride != 0u) {
        w.u32(sp.rawModNameLenOverride);
        w.b.push_back('x');
        return w.b;
    }
    if (sp.rawBadUtf8ModName) {
        const uint8_t bad[3] = {'a', 0xFFu, 'b'};
        w.rawBytes(bad, 3u);
    } else if (sp.rawEmbeddedNulModName) {
        const uint8_t nul[3] = {'a', 0x00u, 'b'};
        w.rawBytes(nul, 3u);
    } else {
        w.str(sp.modName);
    }

    if (sp.overflowFileCount != 0u) {
        w.u32(sp.overflowFileCount);
        return w.b;
    }
    w.u32(1u);
    w.str("Probe.yk");

    if (sp.overflowTypeCount != 0u) {
        w.u32(sp.overflowTypeCount);
        return w.b;
    }
    // 类型表：0=Unit, 1=Int, 2=String, 3=Struct(8B ref), 4=Class(24B, 1 ref, 1 iface), 5=Closure, 6=RawArray<Int>, 7=CallbackHandle, 8=Bool
    w.u32(9u);
    auto emitBasicType = [&](const std::string& nm, uint8_t kind, uint32_t sz, uint32_t al, uint64_t tid = 0ULL) {
        w.u64(tid);
        w.str(nm);
        w.u8(kind);
        w.u32(sz);
        w.u32(al);
        w.u32(0u); // heap_size
        w.u32(0u); // heap_align
        w.u32(0u); // elem_type_idx (0 = none)
        w.u32(0u); // array_len
        w.u32(0u); // field_count
        w.u32(0u); // ro_count
        w.u32(0u); // iface_count
        w.u8(0u); // has_base_vt
        w.u32(0u); // itable_count
        w.u32(0u); // nullable_has_offset
        w.u32(0u); // elem_stride
        w.u32(0u); // sub_count
        w.u32(0u); // ev_count
    };
    emitBasicType("Unit", YK_TYPE_UNIT, 0u, 1u);
    emitBasicType("Int", YK_TYPE_I32, 4u, 4u);
    emitBasicType("String", YK_TYPE_STRING, 8u, 8u, YK_STRING_TYPE_ID);

    // 3: Struct(8B, 1 String field)
    w.u64(0x1111ULL);
    w.str("wire_probe.S");
    w.u8(YK_TYPE_STRUCT);
    w.u32(8u);
    w.u32(sp.structAlign);
    w.u32(0u); // heap_size
    w.u32(0u); // heap_align
    w.u32(0u); // elem_type_idx
    w.u32(0u); // array_len
    w.u32(1u); // field_count
    w.u32(1u); // ro_count
    w.u32(0u); // iface_count
    w.u8(0u); // has_base_vt
    w.u32(0u); // itable_count
    w.u32(0u); // nullable_has_offset
    w.u32(0u); // elem_stride
    w.u32(0u); // sub_count
    w.u32(0u); // ev_count
    w.u32(0u);
    w.u32(sp.structFieldTypeIdx);
    w.u32(sp.structRefOffset);

    // 4: Class(heap_size=24, 1 ref field at 16, 1 itable entry)
    w.u64(0x2222ULL);
    w.str("wire_probe.C");
    w.u8(YK_TYPE_CLASS);
    w.u32(8u);
    w.u32(8u);
    w.u32(sp.classHeapSize);
    w.u32(sp.classHeapAlign);
    w.u32(0u); // elem_type_idx
    w.u32(0u); // array_len
    w.u32(1u); // field_count
    w.u32(1u); // ro_count
    w.u32(1u); // iface_count
    w.u8(sp.baseVtableToStrFuncIdx != UINT32_MAX ? 1u : 0u);
    w.u32(1u); // itable_count
    w.u32(0u); // nullable_has_offset
    w.u32(0u); // elem_stride
    w.u32(0u); // sub_count
    w.u32(0u); // ev_count
    w.u32(16u);
    w.u32(2u);
    w.u32(sp.classRefOffset);
    w.u64(0x9999ULL);
    if (sp.baseVtableToStrFuncIdx != UINT32_MAX) {
        w.u32(sp.baseVtableToStrFuncIdx);
        w.u32(UINT32_MAX);
        w.u32(UINT32_MAX);
    }
    w.u64(0x9999ULL);
    w.u32(1u);
    w.u32(sp.itableMethodFuncIdx);

    emitBasicType("Fn", YK_TYPE_CLOSURE, 8u, 8u, YK_CLOSURE_TYPE_ID);

    // 6: RawArray<Int>
    w.u64(0x3333ULL);
    w.str("RawArray<Int>");
    w.u8(YK_TYPE_RAW_ARRAY);
    w.u32(8u);
    w.u32(8u);
    w.u32(static_cast<uint32_t>(sizeof(YkRawArray)));
    w.u32(8u);
    w.u32(1u); // elem_type_idx = Int
    w.u32(0u); // array_len
    w.u32(0u); // field_count
    w.u32(0u); // ro_count
    w.u32(0u); // iface_count
    w.u8(0u); // has_base_vt
    w.u32(0u); // itable_count
    w.u32(0u); // nullable_has_offset
    w.u32(4u); // elem_stride
    w.u32(0u); // sub_count
    w.u32(0u); // ev_count

    emitBasicType("NativeCallback", YK_TYPE_CALLBACK_HANDLE, 8u, 8u);
    emitBasicType("Boolean", YK_TYPE_BOOL, 1u, 1u);

    if (sp.overflowConstCount != 0u) {
        w.u32(sp.overflowConstCount);
        return w.b;
    }
    w.u32(2u);
    w.u8(sp.const0Kind);
    if (sp.const0Kind == 0u) {
        w.u64(42ULL);
    } else {
        w.str("badk");
    }
    w.u8(sp.const1Kind);
    if (sp.const1Kind == 1u) {
        w.rawBytes(reinterpret_cast<const uint8_t*>(sp.const1Bytes.data()), sp.const1Bytes.size());
    } else {
        w.u64(7ULL);
    }

    // natives = 0, externals = 0
    w.u32(0u);
    w.u32(0u);

    // global_count, func_count, init_func_index, main_func_index
    uint32_t gCount = (sp.overflowGlobalCount != 0u) ? sp.overflowGlobalCount : 1u;
    uint32_t fCount = (sp.overflowFuncCount != 0u) ? sp.overflowFuncCount : 2u;
    w.u32(gCount);
    w.u32(fCount);
    w.i32(sp.initFuncIdx);
    w.i32(sp.mainFuncIdx);
    if (sp.overflowGlobalCount != 0u) {
        return w.b;
    }

    w.u32(sp.global0TypeIdx);
    w.u32(sp.global0ExplicitAlign);
    w.str("g0");
    w.u8(0u);
    w.u8(0u);
    w.str("");
    w.str("Int");

    // singletons = 1
    w.u32(1u);
    w.str("wire_probe.Obj");
    w.u32(sp.singletonInitFuncIdx);

    if (sp.overflowFuncCount != 0u) {
        return w.b;
    }
    // 2 个函数：0 = main(): Int, 1 = initSingleton(): Class
    {
        std::vector<uint64_t> code = sp.fnInsns;
        if (code.empty()) {
            code.push_back(yk_encode_insn_aimm(YK_OP_CONST_POOL, 0u, 0u, 0u));
            code.push_back(yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u));
        }
        uint32_t insnCnt = (sp.overflowInsnCount != 0u) ? sp.overflowInsnCount : static_cast<uint32_t>(code.size());
        w.str("main");
        w.str(sp.fn0ClosureSig);
        w.u32(0u);
        w.u32(sp.fnRetTypeIdx);
        w.u8(0u);
        w.u8(0u);
        w.u32(0u);
        w.u8(0u);
        w.u32(0u);
        w.u16(sp.fnParamCount);
        w.u16(sp.fnRegCount);
        w.u32(insnCnt);
        w.u32(0u); // line_count
        for (uint16_t r = 0; r < sp.fnRegCount; ++r) {
            uint32_t lt = (r < sp.fnLocalTypes.size()) ? sp.fnLocalTypes[r] : 1u;
            w.u32(lt);
        }
        if (sp.overflowInsnCount != 0u) {
            return w.b;
        }
        for (uint64_t ins : code) {
            w.u64(ins);
        }
    }
    {
        uint16_t regCnt1 = (sp.fn1ParamCount > 1u) ? sp.fn1ParamCount : 1u;
        w.str("initSingleton");
        w.str(sp.fn1ClosureSig);
        w.u32(0u);
        w.u32(4u);
        w.u8(0u);
        w.u8(0u);
        w.u32(0u);
        w.u8(0u);
        w.u32(0u);
        w.u16(sp.fn1ParamCount);
        w.u16(regCnt1);
        w.u32(2u);
        w.u32(0u);
        w.u32(4u);
        for (uint16_t r = 1u; r < regCnt1; ++r) {
            w.u32(1u);
        }
        w.u64(yk_encode_insn_aimm(YK_OP_CLASS_ALLOC, 0u, 0u, 4u));
        w.u64(yk_encode_insn_abc(YK_OP_RET, 0u, 0u, 0u, 0u));
    }

    // call_sigs = 1: (Int) -> Int
    w.u32(1u);
    w.u32(sp.callSigRetTypeIdx);
    w.u8(1u);
    w.u8(sp.callSigSuspend);
    w.u32(sp.callSigParamTypeIdx);

    if (sp.overflowDepCount != 0u) {
        w.u32(sp.overflowDepCount);
        return w.b;
    }
    w.u32(0u); // deps
    if (sp.emitAmbiguousHostExports) {
        w.u32(2u); // export_funcs
        w.str("wire_probe::compute$0");
        w.u64(0x5551ULL);
        w.u32(0u);
        w.str("wire_probe::compute$1");
        w.u64(0x5552ULL);
        w.u32(0u);
        w.u32(0u); // import_funcs
    } else {
        w.u32(0u); // export_funcs
        // import_funcs = 1
        w.u32(1u);
        w.str("ext_mod");
        w.str("ext_mod::foo");
        w.u64(0x1234ULL);
        w.u32(sp.importCallSigIdx);
        w.u8(0u);
        w.u32(0u);
    }

    w.u32(0u); // export_type_contracts
    w.u32(0u); // import_type_contracts
    w.u32(0u); // export_body_contracts
    w.u32(0u); // import_body_contracts
    w.u32(0u); // host_types
    w.u32(0u); // value_array_descs
    // callback_sigs = 1: (Int) -> Int
    w.u32(1u);
    w.u8(1u); // param_count = 1
    w.u8(YK_TYPE_I32); // ret_kind
    w.u8(0u); // ret_hfa_kind
    w.u8(0u); // ret_hfa_count
    w.u8(4u); // ret_align
    w.u16(4u); // ret_size
    w.u16(8u); // args_frame_size
    w.u16(8u); // args_frame_align
    w.u8(YK_TYPE_I32); // param[0].kind
    w.u8(0u); // param[0].hfa_kind
    w.u8(0u); // param[0].hfa_count
    w.u8(4u); // param[0].align
    w.u16(4u); // param[0].size
    w.u16(0u); // param[0].frame_offset

    if (sp.emitAmbiguousHostExports) {
        // 两条同参数签名 (Int) 但返回类型分别为 Int 与 String 的导出条目，用于验证返回类型不参与重载消歧且歧义立即拒绝
        w.u32(2u);
        w.str("wire_probe.compute");
        w.str("compute");
        w.u8(1u);
        w.u8(0u);
        w.u8(0u);
        w.u8(0u); // is_suspend
        w.u32(1u);
        w.str("Int");
        w.str("Int");
        w.str("wire_probe::compute$0");
        w.u64(0x5551ULL);

        w.str("wire_probe.compute");
        w.str("compute");
        w.u8(1u);
        w.u8(0u);
        w.u8(0u);
        w.u8(0u); // is_suspend
        w.u32(1u);
        w.str("Int");
        w.str("String");
        w.str("wire_probe::compute$1");
        w.u64(0x5552ULL);
    } else {
        w.u32(0u); // host_export_funcs
    }
    w.u32(0u); // test_entries

    // 迁移身份元数据段（.ykb 7.0 起另带类型迁移标志 mig_flags，含歧义捕获标志）
    for (uint32_t ti = 0u; ti < 9u; ++ti) {
        w.u8(0u);
        w.u8(0u);
        w.str("");
        w.str("");
        w.u64(0ULL);
        w.str("wire_probe");
        w.str(""); // 无泛型接口投影
        w.u64(0ULL);
        w.u64(0ULL);
        w.u64(0ULL);
        w.str("");
        w.u64(0ULL);
        w.u64(0ULL);
    }
    for (uint32_t gi = 0u; gi < gCount; ++gi) {
        w.u8(0u);
        w.str("g0");
        w.str("");
        w.str("Int");
        w.u64(0ULL);
    }
    w.u32(4u); // singleton[0].class_type_idx = wire_probe.C
    w.str("wire_probe.Obj");
    w.str("");
    for (uint32_t fi = 0u; fi < fCount; ++fi) {
        w.u8(0u);
        w.u8(0u);
        w.str("");
        w.str("");
        w.u64(0ULL);
        w.u64(0ULL);
        w.u32(UINT32_MAX);
        w.u64(0ULL);
        w.u32(UINT32_MAX);
        w.u64(0ULL);
        w.u64(0ULL);
    }

    w.u32(0u); // 没有需要跟踪模块状态读取的执行入口
    return w.b;
}

} // namespace
