#include "vm/ykb_internal.h"
#include "yaniko/runtime.h"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using Module = std::unique_ptr<YkVmModule, decltype(&ykvm_free_module)>;
using Bytes = std::vector<uint8_t>;

Bytes readBytes(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream)
        throw std::runtime_error("cannot open bytecode");
    return Bytes(std::istreambuf_iterator<char>(stream), {});
}

Module load(const Bytes& bytes) {
    char error[512]{};
    Module module(ykvm_load_module(bytes.data(), bytes.size(), error, sizeof(error)), ykvm_free_module);
    if (!module)
        throw std::runtime_error(error);
    return module;
}

bool same(const char* a, const char* b) {
    return a == b || (a && b && std::strcmp(a, b) == 0);
}

void require(bool ok, const char* what) {
    if (!ok)
        throw std::runtime_error(what);
}

// 文件比较不能证明热替换资格。两代普通模块在同一空间中先执行，再实际切换、收集并重入
void replaceAndRun(const Bytes& prelude, const Bytes& before, const Bytes& after) {
    std::unique_ptr<YkSpace, decltype(&yk_space_destroy)> space(yk_space_create(), yk_space_destroy);
    require(!!space, "cannot create space");
    auto check = [&](YkStatus status) {
        if (status != YK_OK) {
            const char* detail = yk_space_last_error(space.get());
            throw std::runtime_error("runtime status " + std::to_string(status) + " " + (detail ? detail : ""));
        }
    };
    auto run = [&] {
        int32_t result = -1;
        check(yk_space_call_main(space.get(), "sync_calls", &result));
        require(result == 0, "unexpected control result");
    };
    check(yk_space_register_std_natives(space.get()));
    check(yk_space_load_module(space.get(), prelude.data(), prelude.size(), nullptr, 0));
    check(yk_space_load_module(space.get(), before.data(), before.size(), nullptr, 0));
    run();
    check(yk_space_hot_replace_module(space.get(), after.data(), after.size()));
    check(yk_gc_collect(space.get()));
    run();
}

void contracts(const YkVmContractEntry* a, uint32_t n, const YkVmContractEntry* b, uint32_t m) {
    require(n == m, "contract count changed");
    for (uint32_t i = 0; i < n; ++i)
        require(same(a[i].module_name, b[i].module_name) && same(a[i].key, b[i].key) && a[i].hash == b[i].hash, "type or body contract changed");
}

// 两版用相同路径编译。对整个模块核对契约，对目标源文件额外逐字比较寄存器类型和指令
// 标准库特化体也可能随普通降级修正而变化，单独报告这些指令差异
void compare(const YkVmModule& a, const YkVmModule& b, const std::filesystem::path& source) {
    require(same(a.name, b.name) && a.format_major == b.format_major && a.format_minor == b.format_minor, "ordinary bytecode format changed");
    require(a.func_count == b.func_count && a.type_count == b.type_count && a.const_count == b.const_count && a.call_sig_count == b.call_sig_count, "module tables changed");
    require(a.export_func_count == b.export_func_count && a.import_func_count == b.import_func_count && a.host_func_count == b.host_func_count, "function contract count changed");
    contracts(a.export_type_contracts, a.export_type_contract_count, b.export_type_contracts, b.export_type_contract_count);
    contracts(a.import_type_contracts, a.import_type_contract_count, b.import_type_contracts, b.import_type_contract_count);
    contracts(a.export_body_contracts, a.export_body_contract_count, b.export_body_contracts, b.export_body_contract_count);
    contracts(a.import_body_contracts, a.import_body_contract_count, b.import_body_contracts, b.import_body_contract_count);
    for (uint32_t i = 0; i < a.export_func_count; ++i) {
        const auto& x = a.export_funcs[i];
        const auto& y = b.export_funcs[i];
        require(same(x.symbol_key, y.symbol_key) && x.sig_hash == y.sig_hash && x.func_idx == y.func_idx, "export contract changed");
    }
    for (uint32_t i = 0; i < a.import_func_count; ++i) {
        const auto& x = a.import_funcs[i];
        const auto& y = b.import_funcs[i];
        require(same(x.module_name, y.module_name) && same(x.symbol_key, y.symbol_key) && x.sig_hash == y.sig_hash && x.call_sig_idx == y.call_sig_idx, "import contract changed");
    }
    for (uint32_t i = 0; i < a.host_func_count; ++i) {
        const auto& x = a.host_funcs[i];
        const auto& y = b.host_funcs[i];
        require(!x.is_suspend && !y.is_suspend && same(x.qualified_name, y.qualified_name) && same(x.export_symbol_key, y.export_symbol_key) && x.sig_hash == y.sig_hash, "host contract changed");
    }
    for (uint32_t i = 0; i < a.type_count; ++i) {
        const auto& x = a.types[i];
        const auto& y = b.types[i];
        require(x.desc.type_id == y.desc.type_id && x.mig_layout_hash == y.mig_layout_hash && x.rep_hash == y.rep_hash && x.inst_rep_hash == y.inst_rep_hash, "type identity or layout changed");
    }
    for (uint32_t i = 0; i < a.const_count; ++i) {
        const auto& x = a.consts[i];
        const auto& y = b.consts[i];
        require(x.kind == y.kind && x.u64_val == y.u64_val && x.str_len == y.str_len && (!x.str_len || !std::memcmp(x.str_val, y.str_val, x.str_len)), "constant pool changed");
    }
    for (uint32_t i = 0; i < a.call_sig_count; ++i) {
        const auto& x = a.call_sigs[i];
        const auto& y = b.call_sigs[i];
        require(!x.is_suspend && !y.is_suspend && x.ret_type_idx == y.ret_type_idx && x.param_count == y.param_count && (!x.param_count || !std::memcmp(x.param_type_indices, y.param_type_indices, x.param_count * sizeof(uint32_t))),
                "call signature changed");
    }
    uint32_t matched = 0;
    for (uint32_t i = 0; i < a.func_count; ++i) {
        const auto& x = a.funcs[i];
        const auto& y = b.funcs[i];
        require(same(x.name, y.name) && same(x.func_info.file, y.func_info.file) && !x.coro && !y.coro, "ordinary function identity or capability changed");
        require(x.param_count == y.param_count && x.ret_type_idx == y.ret_type_idx && x.mig_call_sig_hash == y.mig_call_sig_hash && x.mig_vslot_sig_hash == y.mig_vslot_sig_hash, "calling convention changed");
        const bool exact = x.reg_count == y.reg_count && x.insn_count == y.insn_count && (!x.reg_count || !std::memcmp(x.local_type_indices, y.local_type_indices, x.reg_count * sizeof(uint32_t))) &&
                           (!x.insn_count || !std::memcmp(x.insns, y.insns, x.insn_count * sizeof(uint64_t)));
        const std::filesystem::path path(reinterpret_cast<const char8_t*>(x.func_info.file));
        if (path.lexically_normal() == source.lexically_normal()) {
            require(exact && x.mig_self_body_hash == y.mig_self_body_hash, "control function bytecode changed");
            ++matched;
        } else if (!exact) {
            std::cout << "Dependency code changed: " << x.name << " (" << x.func_info.file << ")\n";
        }
    }
    require(matched > 0, "no functions from control file");
    std::cout << "Matched contracts for " << a.func_count << " functions, " << matched << " control bodies byte-for-byte\n";
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    try {
        require(argc == 6, "usage: artifact_compat before.ykb after.ykb source.yk before-std.ykb after-std.ykb");
        const auto before = readBytes(argv[1]);
        const auto after = readBytes(argv[2]);
        compare(*load(before), *load(after), std::filesystem::absolute(argv[3]));
        yk_vm_install();
        replaceAndRun(readBytes(argv[4]), before, after);
        replaceAndRun(readBytes(argv[5]), after, before);
        std::cout << "Replaced and ran ordinary modules in both directions on the current VM\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "Compatibility check failed: " << e.what() << '\n';
        return 1;
    }
}
