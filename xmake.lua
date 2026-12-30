set_project("YaniKo")
set_xmakever("2.9.0")

add_rules("mode.debug", "mode.release")
add_rules("plugin.compile_commands.autoupdate", { outputdir = "." })

set_languages("c11", "cxx20")
set_encodings("utf-8")

if not has_config("toolchain") then
    set_toolchains("clang-cl", { llvm = true })
end

option("yk_crt")
    set_default("MD")
    set_showmenu(true)
    set_values("MD", "MT")
    set_description("MSVC runtime library linkage (MD or MT)")
option_end()

if is_config("yk_crt", "MT") then
    set_runtimes(is_mode("debug") and "MTd" or "MT")
else
    set_runtimes(is_mode("debug") and "MDd" or "MD")
end

local function yk_arch_tag()
    return is_arch("arm64") and "arm64" or "x64"
end

local function yk_is_cross()
    local host_arch = os.arch()
    local host_is_arm64 = (host_arch == "arm64" or host_arch == "aarch64")
    return is_arch("arm64") and (not host_is_arm64)
end

local function yk_build_root()
    local plat = get_config("plat") or "windows"
    local mode = get_config("mode") or "debug"
    return path.join(os.projectdir(), "build", plat, yk_arch_tag(), mode)
end

local function yk_bin_dir()
    return path.join(yk_build_root(), "bin")
end

local function yk_lib_dir()
    return path.join(yk_build_root(), "lib")
end

local function yk_gen_dir()
    return path.join(yk_build_root(), "generated")
end

-- 通用编译警告与宏配置（兼容 clang-cl / msvc / llvm）
rule("yk.common")
    on_load(function(target)
        target:add("defines", "WIN32_LEAN_AND_MEAN", "NOMINMAX")
        local tc = get_config("toolchain") or "clang-cl"
        if tc == "llvm" or tc == "clang" then
            target:add("cxflags", "-Wall", "-Wextra", "-Werror", "-Wno-missing-field-initializers", { force = true })
        else
            if tc:find("clang-cl", 1, true) == 1 then
                target:add("cxflags", "/W4", "/WX", "/permissive-", "-Wno-missing-field-initializers", { force = true })
            else
                target:add("cxflags", "/W4", "/WX", "/permissive-", { force = true })
            end
            target:add("cxxflags", "/bigobj", { force = true })
        end
    end)
rule_end()

-- 运行时核心（C11，严禁引用 ykrt_vm / ykc / ykdev 符号）
target("ykrt_core")
    set_kind("static")
    add_rules("yk.common")
    set_targetdir(yk_lib_dir())
    add_files(
        "ykrt/core/space.c",
        "ykrt/core/coro.c",
        "ykrt/core/task_tree.c",
        "ykrt/core/coro_update.c",
        "ykrt/core/completion.c",
        "ykrt/core/timer.c",
        "ykrt/core/module_instance.c",
        "ykrt/core/hot_swap_support.c",
        "ykrt/core/host_call.c",
        "ykrt/core/type_sig.c",
        "ykrt/core/host_types.c",
        "ykrt/core/hot_swap_txn.c",
        "ykrt/core/exec_eligibility.c",
        "ykrt/core/type_rep.c",
        "ykrt/core/concrete.c",
        "ykrt/core/pe_loader.c",
        "ykrt/core/gc_string.c",
        "ykrt/core/format.c",
        "ykrt/core/callback_trampoline.c",
        "ykrt/core/yklib_loader.c"
    )
    add_includedirs("include", { public = true })
    add_includedirs("ykrt")
    after_build(function(target)
        import("lib.detect.find_program")
        local lib_file = target:targetfile()
        assert(os.isfile(lib_file), "ykrt_core archive not found: " .. tostring(lib_file))

        local llvm_nm = nil
        local env_dir = os.getenv("YANI_LLVM_DIR")
        if env_dir and #env_dir > 0 then
            local cand_bin = path.join(env_dir, "bin", "llvm-nm.exe")
            local cand_flat = path.join(env_dir, "llvm-nm.exe")
            if os.isfile(cand_bin) then
                llvm_nm = cand_bin
            elseif os.isfile(cand_flat) then
                llvm_nm = cand_flat
            end
        end
        if not llvm_nm then
            for _, dir in ipairs((os.getenv("PATH") or ""):split(";", { plain = true })) do
                if #dir > 0 and os.isfile(path.join(dir, "llvm-nm.exe")) and os.isfile(path.join(dir, "lld-link.exe")) then
                    llvm_nm = path.join(dir, "llvm-nm.exe")
                    break
                end
            end
        end
        if not llvm_nm then
            llvm_nm = find_program("llvm-nm")
        end

        local outdata = nil
        if llvm_nm then
            outdata = os.iorunv(llvm_nm, { "--undefined-only", lib_file })
        else
            local dumpbin = find_program("dumpbin")
            assert(dumpbin, "neither llvm-nm nor dumpbin found to verify ykrt_core symbol isolation")
            outdata = os.iorunv(dumpbin, { "/SYMBOLS", lib_file })
        end

        for _, line in ipairs((outdata or ""):split("\n", { plain = true })) do
            local is_undef = (llvm_nm ~= nil) or (line:find("UNDEF", 1, true) ~= nil)
            if is_undef then
                if line:find("ykvm_", 1, true) or line:find("yk_vm_", 1, true) or line:find("ykb_", 1, true) or line:find("yk_vm_install", 1, true) then
                    raise("ykrt_core must not reference ykrt_vm symbols, found: " .. line)
                end
                if line:find("yk_compile", 1, true) or line:find("yk_plugin_", 1, true) or line:find("yk_dev_", 1, true) or line:find("@yk@@", 1, true) or line:find("_ZN2yk", 1, true) then
                    raise("ykrt_core must not reference ykc/ykdev symbols, found: " .. line)
                end
            end
        end
        cprint("${color.success}[check] Verified ykrt_core has zero references to ykrt_vm/ykc/ykdev symbols")
    end)
target_end()

-- 字节码虚拟机（C11，向 ykrt_core 注册）
target("ykrt_vm")
    set_kind("static")
    add_rules("yk.common")
    set_targetdir(yk_lib_dir())
    add_deps("ykrt_core")
    add_files(
        "ykrt/vm/ykb_loader.c",
        "ykrt/vm/vm_compat.c",
        "ykrt/vm/vm_hotswap.c",
        "ykrt/vm/vm.c"
    )
    add_includedirs("include", { public = true })
    add_includedirs("ykrt")
target_end()

-- 零 CRT 原生模块映像支持目标文件（单文件内嵌 __chkstk 汇编 -> 单 ykimage_support_<arch>.obj）
target("ykimage_support")
    set_kind("phony")
    on_build(function(target)
        import("core.project.depend")
        import("lib.detect.find_program")
        local arch_tag = is_arch("arm64") and "arm64" or "x64"
        local triple = (arch_tag == "arm64") and "aarch64-pc-windows-msvc" or "x86_64-pc-windows-msvc"
        local plat = get_config("plat") or "windows"
        local mode = get_config("mode") or "debug"
        local lib_dir = path.join(os.projectdir(), "build", plat, arch_tag, mode, "lib")
        local out_obj = path.join(lib_dir, "ykimage_support_" .. arch_tag .. ".obj")
        local default_obj = path.join(lib_dir, "ykimage_support.obj")
        local src_c = path.join(os.projectdir(), "ykrt", "core", "image_support.c")
        local inc_dir = path.join(os.projectdir(), "include")
        local dep_files = {
            src_c,
            path.join(inc_dir, "yaniko", "aot.h"),
            path.join(inc_dir, "yaniko", "runtime.h"),
        }
        depend.on_changed(function()
            local clang = nil
            local env_dir = os.getenv("YANI_LLVM_DIR")
            if env_dir and #env_dir > 0 then
                local cand_bin = path.join(env_dir, "bin", "clang.exe")
                local cand_flat = path.join(env_dir, "clang.exe")
                if os.isfile(cand_bin) then
                    clang = cand_bin
                elseif os.isfile(cand_flat) then
                    clang = cand_flat
                end
            end
            if not clang then
                for _, dir in ipairs((os.getenv("PATH") or ""):split(";", { plain = true })) do
                    if #dir > 0 and os.isfile(path.join(dir, "clang.exe")) and os.isfile(path.join(dir, "lld-link.exe")) then
                        clang = path.join(dir, "clang.exe")
                        break
                    end
                end
            end
            if not clang then
                clang = find_program("clang")
            end
            assert(clang, "clang.exe not found; install Windows LLVM or set YANI_LLVM_DIR")
            os.mkdir(lib_dir)
            os.vrunv(clang, {
                "--target=" .. triple,
                "-std=c11",
                "-ffreestanding",
                "-nostdlibinc",
                "-O2",
                "-fno-builtin",
                "-fno-stack-protector",
                "-funwind-tables",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-I" .. inc_dir,
                "-c",
                src_c,
                "-o",
                out_obj,
            })
            os.cp(out_obj, default_obj)
        end, { files = dep_files, values = { triple, out_obj }, dependfile = out_obj .. ".d" })
    end)
target_end()

-- 编译器库（C++20）
-- 内嵌 std 源码头文件（yk_std_sources.hpp）生成：build.fence 使依赖目标在生成完成后才开始编译，
-- 避免跨目标并行编译在干净的构建目录（如 ARM64 交叉构建）中先于生成编译包含它的源文件
target("yk_std_sources")
    set_kind("phony")
    set_policy("build.fence", true)
    on_build(function(target)
        local arch_tag = is_arch("arm64") and "arm64" or "x64"
        local plat = get_config("plat") or "windows"
        local mode = get_config("mode") or "debug"
        local out_dir = path.join(os.projectdir(), "build", plat, arch_tag, mode, "generated")
        local std_src_dir = path.join(os.projectdir(), "std", "src")
        local files = os.files(path.join(std_src_dir, "**.yk"))
        local rels = {}
        for _, f in ipairs(files) do
            local rel = (path.translate(path.relative(f, std_src_dir)):gsub("\\", "/"))
            table.insert(rels, { rel = rel, abs = f })
        end
        table.sort(rels, function(a, b) return a.rel < b.rel end)

        local parts = {
            "#pragma once\n\n",
            "#include <cstddef>\n",
            "#include <vector>\n\n",
            "namespace yk {\n\n",
            "struct EmbeddedStdFile {\n",
            "    const char* filePath;\n",
            "    const char* sourceUtf8;\n",
            "    size_t sourceLen;\n",
            "};\n\n",
            "inline const std::vector<EmbeddedStdFile>& builtinStdSourceFiles() {\n",
            "    static const std::vector<EmbeddedStdFile> kFiles = {\n",
        }
        for _, item in ipairs(rels) do
            local raw = io.readfile(item.abs, { encoding = "binary" }) or ""
            local vpath = "std/src/" .. item.rel
            table.insert(parts, string.format('        { "%s", R"YKSTD_DELIM(%s)YKSTD_DELIM", sizeof(R"YKSTD_DELIM(%s)YKSTD_DELIM") - 1u },\n', vpath, raw, raw))
        end
        table.insert(parts, "    };\n    return kFiles;\n}\n\n} // namespace yk\n")

        local content = table.concat(parts)
        os.mkdir(out_dir)
        local out_file = path.join(out_dir, "yk_std_sources.hpp")
        if os.isfile(out_file) then
            local old = io.readfile(out_file, { encoding = "binary" })
            if old == content then
                return
            end
        end
        io.writefile(out_file, content, { encoding = "binary" })
    end)
target_end()

local function yk_compiler_sources()
    add_files(
        "ykc/common/manifest.cpp",
        "ykc/common/types.cpp",
        "ykc/frontend/lexer.cpp",
        "ykc/frontend/parser.cpp",
        "ykc/frontend/typechecker.cpp",
        "ykc/frontend/typechecker_expr.cpp",
        "ykc/frontend/typechecker_generics.cpp",
        "ykc/frontend/typechecker_modules.cpp",
        "ykc/frontend/hir_inliner.cpp",
        "ykc/frontend/hir_verify.cpp",
        "ykc/frontend/hir_pipeline.cpp",
        "ykc/frontend/hir_logical.cpp",
        "ykc/frontend/hir_sharing.cpp",
        "ykc/frontend/hir_layers.cpp",
        "ykc/frontend/hir_fingerprint.cpp",
        "ykc/frontend/plugin_host.cpp",
        "ykc/lowering/lowering.cpp",
        "ykc/lowering/coroutine.cpp",
        "ykc/backend/bytecode_emitter.cpp",
        "ykc/backend/mangler.cpp",
        "ykc/backend/c11_emitter.cpp",
        "ykc/compiler_api.cpp",
        "ykc/yklib_archive.cpp"
    )
    add_deps("yk_std_sources")
end

target("ykc")
    set_kind("static")
    add_rules("yk.common")
    set_targetdir(yk_lib_dir())
    yk_compiler_sources()
    add_includedirs("include", { public = true })
    add_includedirs("ykc", "ykrt", yk_gen_dir())
target_end()

-- 开发期热更新编排库（C++20）
target("ykdev")
    set_kind("static")
    add_rules("yk.common")
    set_targetdir(yk_lib_dir())
    add_deps("ykc", "ykrt_vm", "ykrt_core")
    add_files("ykdev/dev_session.cpp")
    add_includedirs("include", { public = true })
    add_includedirs("ykdev", "ykc", "ykrt")
target_end()

-- 最小宿主壳：yani-host.exe
target("yani_host")
    set_kind("binary")
    set_basename("yani-host")
    add_rules("yk.common")
    set_targetdir(yk_bin_dir())
    add_deps("ykrt_vm", "ykrt_core")
    add_files("cli/host_main.c")
    add_includedirs("include")
target_end()

-- CLI：yani.exe
target("yani")
    set_kind("binary")
    add_rules("yk.common")
    set_targetdir(yk_bin_dir())
    add_deps("ykdev", "ykc", "ykrt_vm", "ykrt_core", "ykimage_support")
    add_files(
        "cli/main.cpp",
        "cli/discovery.cpp",
        "cli/local_config.cpp",
        "cli/llvm_toolchain.cpp"
    )
    add_includedirs("include", "cli", "ykc")
    on_load(function(target)
        local arch_tag = is_arch("arm64") and "arm64" or "x64"
        local plat = get_config("plat") or "windows"
        local mode = get_config("mode") or "debug"
        local root = path.join(os.projectdir(), "build", plat, arch_tag, mode)
        local function norm(p) return (path.translate(p):gsub("\\", "/")) end
        target:add("defines",
            'YK_DEFAULT_INCLUDE_DIR="' .. norm(path.join(os.projectdir(), "include")) .. '"',
            'YK_DEFAULT_LIB_DIR="' .. norm(path.join(root, "lib")) .. '"',
            'YK_DEFAULT_BIN_DIR="' .. norm(path.join(root, "bin")) .. '"',
            'YK_DEFAULT_STD_DIR="' .. norm(path.join(os.projectdir(), "std")) .. '"',
            'YK_DEFAULT_IMAGE_SUPPORT_SRC="' .. norm(path.join(os.projectdir(), "ykrt", "core", "image_support.c")) .. '"'
        )
        local tc = get_config("toolchain") or "clang-cl"
        if tc == "llvm" or tc == "clang" then
            target:add("ldflags", "-Wl,/STACK:16777216", { force = true })
        else
            target:add("ldflags", "/STACK:16777216", { force = true })
        end
    end)
target_end()

-- 对外头文件纯 C11 编译检查（常规模式与 YK_AOT_IMAGE 映像编译模式）
target("c_header_check")
    set_kind("object")
    add_rules("yk.common")
    add_files("tests/c_header_check.c", "tests/c_aot_header_check.c")
    add_includedirs("include")
target_end()

target("c_aot_image_header_check")
    set_kind("phony")
    on_build(function(target)
        import("core.project.depend")
        import("lib.detect.find_program")
        local arch_tag = is_arch("arm64") and "arm64" or "x64"
        local triple = (arch_tag == "arm64") and "aarch64-pc-windows-msvc" or "x86_64-pc-windows-msvc"
        local plat = get_config("plat") or "windows"
        local mode = get_config("mode") or "debug"
        local out_obj = path.join(os.projectdir(), "build", plat, arch_tag, mode, "generated", "c_aot_image_freestanding_check.obj")
        local src_c = path.join(os.projectdir(), "tests", "c_aot_image_header_check.c")
        local inc_dir = path.join(os.projectdir(), "include")
        local dep_files = {
            src_c,
            path.join(inc_dir, "yaniko", "aot.h"),
            path.join(inc_dir, "yaniko", "runtime.h"),
        }
        depend.on_changed(function()
            local clang = nil
            local env_dir = os.getenv("YANI_LLVM_DIR")
            if env_dir and #env_dir > 0 then
                local cand_bin = path.join(env_dir, "bin", "clang.exe")
                local cand_flat = path.join(env_dir, "clang.exe")
                if os.isfile(cand_bin) then
                    clang = cand_bin
                elseif os.isfile(cand_flat) then
                    clang = cand_flat
                end
            end
            if not clang then
                for _, dir in ipairs((os.getenv("PATH") or ""):split(";", { plain = true })) do
                    if #dir > 0 and os.isfile(path.join(dir, "clang.exe")) and os.isfile(path.join(dir, "lld-link.exe")) then
                        clang = path.join(dir, "clang.exe")
                        break
                    end
                end
            end
            if not clang then
                clang = find_program("clang")
            end
            assert(clang, "clang.exe not found for freestanding header check")
            os.mkdir(path.directory(out_obj))
            os.vrunv(clang, {
                "--target=" .. triple,
                "-std=c11",
                "-ffreestanding",
                "-nostdlibinc",
                "-fno-builtin",
                "-fno-stack-protector",
                "-funwind-tables",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-I" .. inc_dir,
                "-c",
                src_c,
                "-o",
                out_obj,
            })
        end, { files = dep_files, values = { triple, out_obj }, dependfile = out_obj .. ".d" })
    end)
target_end()

-- 独立输出目录下的 @External 测试原生 C DLL（不在 bin/ 下，验证空间搜索目录隔离）
target("yk_ext_test")
    set_kind("shared")
    set_basename("yk_ext_test")
    add_rules("yk.common")
    set_targetdir(path.join(yk_build_root(), "ext_test_dll"))
    add_files("tests/ext_dll/ext_test.c")
target_end()

target("yk_ext_iso_a")
    set_kind("shared")
    set_basename("yk_ext_iso")
    add_rules("yk.common")
    set_targetdir(path.join(yk_build_root(), "ext_iso_a"))
    add_files("tests/ext_dll/ext_iso_a.c")
target_end()

target("yk_ext_iso_b")
    set_kind("shared")
    set_basename("yk_ext_iso")
    add_rules("yk.common")
    set_targetdir(path.join(yk_build_root(), "ext_iso_b"))
    add_files("tests/ext_dll/ext_iso_b.c")
target_end()

-- 标准库独立模块产物 std.ykb / std_<arch>.ykn（非交叉编译时构建）
target("yk_std_modules")
    set_kind("phony")
    add_deps("yani", "ykimage_support")
    on_build(function(target)
        local host_arch = os.arch()
        local host_is_arm64 = (host_arch == "arm64" or host_arch == "aarch64")
        if is_arch("arm64") and (not host_is_arm64) then
            return
        end
        import("core.project.depend")
        local arch_tag = is_arch("arm64") and "arm64" or "x64"
        local plat = get_config("plat") or "windows"
        local mode = get_config("mode") or "debug"
        local root = path.join(os.projectdir(), "build", plat, arch_tag, mode)
        local bin_dir = path.join(root, "bin")
        local lib_dir = path.join(root, "lib")
        local std_dir = path.join(os.projectdir(), "std")
        local yani_exe = target:dep("yani"):targetfile()
        local support_obj = path.join(lib_dir, "ykimage_support_" .. arch_tag .. ".obj")
        local out_ykb = path.join(bin_dir, "std.ykb")
        local out_ykn = path.join(bin_dir, "std_" .. arch_tag .. ".ykn")

        local dep_files = os.files(path.join(std_dir, "src", "**.yk"))
        table.insert(dep_files, path.join(std_dir, "yaniko.module.yaml"))
        table.insert(dep_files, yani_exe)
        table.insert(dep_files, support_obj)

        depend.on_changed(function()
            os.mkdir(bin_dir)
            os.vrunv(yani_exe, { "build", std_dir, "--bytecode", "--out", out_ykb })
            os.vrunv(yani_exe, { "build", std_dir, "--aot", "--target", arch_tag, "--out", out_ykn })
        end, { files = dep_files, values = { arch_tag, out_ykb, out_ykn }, dependfile = out_ykn .. ".d" })
    end)
target_end()

for _, core_only in ipairs({false, true}) do
    target(core_only and "m6ex2_core" or "m6ex2_driver")
        set_kind("binary")
        set_default(false)
        add_rules("yk.common")
        set_targetdir(yk_bin_dir())
        add_files("tests/m6ex2/driver.cpp")
        add_includedirs("include", "ykrt")
        if core_only then
            add_defines("YK_M6EX2_AOT_ONLY")
        else
            add_deps("ykrt_vm")
        end
        add_deps("ykrt_core")
    target_end()
end

-- 性能基准由 tests/bench.ps1 单独运行
target("yk_bench")
    set_kind("binary")
    set_default(false)
    add_rules("yk.common")
    set_targetdir(yk_bin_dir())
    add_deps("ykc", "ykrt_vm", "ykrt_core")
    add_deps("yk_std_modules", {inherit = false})
    add_deps("yk_std_sources", { inherit = false })
    add_files("tests/bench.cpp")
    add_includedirs("ykc", "ykrt", yk_gen_dir())
    add_syslinks("psapi")
target_end()

-- 产物兼容性验证使用与产品相同的字节码读取器
target("artifact_compat")
    set_kind("binary")
    set_default(false)
    add_rules("yk.common")
    set_targetdir(yk_bin_dir())
    add_deps("ykrt_vm", "ykrt_core")
    add_files("tests/coroutine/compat.cpp")
    add_includedirs("include", "ykrt")
target_end()

-- 协程基准测试宿主，脚本与产物由 tests/coroutine/bench.ps1 在临时目录生成
target("coroutine_bench")
    set_kind("binary")
    set_default(false)
    add_rules("yk.common")
    set_targetdir(yk_bin_dir())
    add_deps("ykrt_vm", "ykrt_core")
    add_deps("yani", "yani_host", "yk_std_modules", { inherit = false })
    add_files("tests/coroutine/bench/bench.cpp")
    add_includedirs("include", "ykrt")
    add_syslinks("psapi")
target_end()

-- 测试套件与双模运行器
for offset, name in ipairs({"probe", "mismatch"}) do
    target("yk_plugin_" .. name)
        set_kind("shared")
        add_rules("yk.common")
        set_targetdir(yk_bin_dir())
        add_includedirs("include")
        add_defines("VERSION_OFFSET=" .. (offset - 1))
        add_files("tests/plugins/probe.c")
    target_end()
end

for _, name in ipairs({"context", "guard", "invalid"}) do
    target("yk_plugin_" .. name)
        set_kind("shared")
        add_rules("yk.common")
        set_targetdir(yk_bin_dir())
        add_includedirs("include")
        add_files("tests/plugins/" .. name .. ".c")
    target_end()
end

local function yk_frontend_suite()
    add_files(
        "tests/main.cpp",
        "tests/unit/test_frontend.cpp",
        "tests/unit/test_suspend_frontend.cpp",
        "tests/unit/test_coroutine_lowering.cpp",
        "tests/unit/test_generics.cpp",
        "tests/runner/case_runner.cpp"
    )
    -- 跨模块接口默认体的降级测试在两个前端目标中都重放上下文插件
    add_files("tests/plugins/context.c", {defines = {"yk_plugin_pass=yk_memory_context"}})
    add_includedirs("include", "ykc", "ykrt", "cli", "tests", yk_gen_dir())
    add_syslinks("shell32")
    on_load(function(target)
        local arch_tag = is_arch("arm64") and "arm64" or "x64"
        local plat = get_config("plat") or "windows"
        local mode = get_config("mode") or "debug"
        local bin_dir = path.join(os.projectdir(), "build", plat, arch_tag, mode, "bin")
        local function norm(p) return (path.translate(p):gsub("\\", "/")) end
        target:add("defines",
            'YK_DEFAULT_STD_DIR="' .. norm(path.join(os.projectdir(), "std")) .. '"',
            'YK_DEFAULT_BIN_DIR="' .. norm(bin_dir) .. '"',
            'YK_STD_YKB_PATH="' .. norm(path.join(bin_dir, "std.ykb")) .. '"',
            'YK_STD_YKN_PATH="' .. norm(path.join(bin_dir, "std_" .. arch_tag .. ".ykn")) .. '"'
        )
    end)
end

target("yk_tests")
    set_kind("binary")
    add_rules("yk.common")
    set_targetdir(yk_bin_dir())
    add_deps("ykdev", "ykc", "ykrt_vm", "ykrt_core", "c_header_check", "yk_plugin_probe", "yk_plugin_mismatch", "yk_plugin_context", "yk_plugin_guard", "yk_plugin_invalid")
    add_deps("c_aot_image_header_check", "yk_ext_test", "yk_std_modules", "yani", "yani_host", { inherit = false })
    add_deps("yk_std_sources", { inherit = false })
    yk_frontend_suite()
    add_files(
        "tests/unit/test_plugins.cpp",
        "tests/unit/test_native_contracts.cpp",
        "tests/unit/test_bytecode.cpp",
        "tests/unit/test_dev_service.cpp",
        "tests/unit/test_archives.cpp",
        "tests/unit/test_logical_types.cpp",
        "tests/unit/test_lowering.cpp",
        "tests/unit/test_runtime_vm.cpp",
        "tests/unit/test_aot.cpp",
        "tests/unit/test_multimodule.cpp",
        "tests/unit/test_toolchain.cpp",
        "cli/local_config.cpp",
        "cli/llvm_toolchain.cpp"
    )
    for _, name in ipairs({"guard", "invalid"}) do
        add_files("tests/plugins/" .. name .. ".c", {defines = {"yk_plugin_pass=yk_memory_" .. name}})
    end
    -- 测试专用副本使用独立符号，避免给发布库增加故障开关
    add_files("ykrt/vm/vm.c", "ykrt/vm/vm_hotswap.c", "ykc/compiler_api.cpp", "tests/unit/test_compiler_faults.cpp", "tests/unit/test_hir.cpp", {defines = {
        "YK_FAULT_TEST", "yk_vm_install=yk_test_vm_install", "compileWithStdToLirDump=testCompileWithStdToLirDump", "yk_compile_with_plugins=yk_test_compile_with_plugins", "yk_compile_linked=yk_test_compile_linked",
        "yk_compile=yk_test_compile", "yk_compile_module=yk_test_compile_module", "yk_compile_succeeded=yk_test_compile_succeeded",
        "yk_compile_diag_at=yk_test_compile_diag_at", "yk_compile_diag_count=yk_test_compile_diag_count", "yk_compile_output_bytes=yk_test_compile_output_bytes",
        "yk_compile_module_symbol=yk_test_compile_module_symbol", "yk_compile_result_destroy=yk_test_compile_result_destroy"
    }})
target_end()

if not yk_is_cross() then
    target("pure_aot_mod_image")
        set_kind("phony")
        add_deps("yani", "ykimage_support")
        on_build(function(target)
            import("core.project.depend")
            local arch_tag = is_arch("arm64") and "arm64" or "x64"
            local plat = get_config("plat") or "windows"
            local mode = get_config("mode") or "debug"
            local root = path.join(os.projectdir(), "build", plat, arch_tag, mode)
            local gen_dir = path.join(root, "generated")
            local lib_dir = path.join(root, "lib")
            local yani_exe = target:dep("yani"):targetfile()
            local src_yk = path.join(os.projectdir(), "tests", "pure_aot", "pure_aot_mod.yk")
            local out_ykn = path.join(gen_dir, "pure_aot_mod.ykn")
            local support_obj = path.join(lib_dir, "ykimage_support_" .. arch_tag .. ".obj")
            depend.on_changed(function()
                os.mkdir(gen_dir)
                os.vrunv(yani_exe, { "build", src_yk, "--aot", "--target", arch_tag, "--out", gen_dir })
            end, { files = { src_yk, yani_exe, support_obj }, values = { arch_tag, out_ykn }, dependfile = out_ykn .. ".d" })
        end)
    target_end()

    -- 混跑与纯 core 进程共用这对真实模块，每个后端只生成一份
    target("coroutine_test_images")
        set_kind("phony")
        add_deps("yani", "ykimage_support", "yk_plugin_guard", "yk_plugin_context")
        on_build(function(target)
            import("core.project.depend")
            local arch_tag = is_arch("arm64") and "arm64" or "x64"
            local root = path.join(os.projectdir(), "build", get_config("plat") or "windows", arch_tag, get_config("mode") or "debug")
            local dst = path.join(root, "generated", "coroutine")
            local src = path.join(os.projectdir(), "tests", "coroutine")
            local yani = target:dep("yani"):targetfile()
            local guard = target:dep("yk_plugin_guard"):targetfile()
            local context = target:dep("yk_plugin_context"):targetfile()
            local inputs = { yani, guard, context, path.join(root, "lib", "ykimage_support_" .. arch_tag .. ".obj") }
            local missing = false
            local scripts = { "coro_host", "coro_scalars", "coro_ffi", "coro_trace" }
            local function expect_images(name)
                missing = missing or not os.isfile(path.join(dst, name .. ".ykb")) or not os.isfile(path.join(dst, name .. ".ykn"))
            end
            for _, name in ipairs(scripts) do
                table.insert(inputs, path.join(src, name .. ".yk"))
                expect_images(name)
            end
            for _, name in ipairs({ "coro_io", "coro_ui" }) do
                table.insert(inputs, path.join(src, name, "yaniko.module.yaml"))
                for _, file in ipairs(os.files(path.join(src, name, "src", "**.yk"))) do
                    table.insert(inputs, file)
                end
                expect_images(name)
            end
            depend.on_changed(function()
                os.mkdir(dst)
                for _, backend in ipairs({ "--bytecode", "--aot" }) do
                    os.vrunv(yani, { "build", path.join(src, "coro_ui"), backend, "--target", arch_tag, "--out", dst })
                    for _, name in ipairs(scripts) do
                        local args = { "build", path.join(src, name .. ".yk"), backend, "--target", arch_tag, "--out", dst }
                        if name == "coro_trace" then
                            table.insert(args, "--plugin=" .. guard)
                            table.insert(args, "--plugin=" .. context)
                        end
                        os.vrunv(yani, args)
                    end
                end
            end, { changed = missing, files = inputs, values = { arch_tag, dst }, dependfile = path.join(dst, "workflow.d") })
        end)
    target_end()

    local function yk_asan_host()
        set_policy("build.sanitizer.address", true)
        -- 把工具链自带的 ASan 动态运行时放到可执行文件旁，使测试不依赖 PATH
        after_build(function(target)
            local cc = target:tool("cc")
            local arch = is_arch("arm64") and "aarch64" or "x86_64"
            local dlls = os.files(path.join(path.directory(cc), "..", "lib", "clang", "*", "lib", "windows", "clang_rt.asan_dynamic-" .. arch .. ".dll"))
            if #dlls > 0 then
                os.cp(dlls[1], target:targetdir())
            end
        end)
    end

    -- 独立 C++20 宿主，纯 AOT 目标在链接阶段即检查 core 是否自足
    for _, test_name in ipairs({ "coroutine_cpp_host", "coroutine_cpp_aot", "coroutine_cpp_host_asan" }) do
        target(test_name)
            set_kind("binary")
            add_rules("yk.common")
            set_targetdir(yk_bin_dir())
            set_exceptions("cxx")
            if test_name == "coroutine_cpp_host_asan" then
                set_default(false)
                yk_asan_host()
                add_files("ykrt/core/*.c|image_support.c", "ykrt/vm/*.c")
                add_includedirs("ykrt")
                add_syslinks("user32", "bcrypt", "psapi", "shell32")
            elseif test_name == "coroutine_cpp_host" then
                add_deps("ykrt_vm", "ykrt_core")
            else
                add_defines("YK_CORO_PURE_AOT")
                add_deps("ykrt_core")
            end
            add_deps("yk_std_modules", "coroutine_test_images", { inherit = false })
            add_files("tests/coroutine/workflow.cpp")
            add_includedirs("include")
            on_load(function(target)
                local arch_tag = is_arch("arm64") and "arm64" or "x64"
                local root = path.join(os.projectdir(), "build", get_config("plat") or "windows", arch_tag, get_config("mode") or "debug")
                local function norm(p) return (path.translate(p):gsub("\\", "/")) end
                target:add("defines",
                    'YK_CORO_DIR="' .. norm(path.join(root, "generated", "coroutine")) .. '"',
                    'YK_STD_YKB_PATH="' .. norm(path.join(root, "bin", "std.ykb")) .. '"',
                    'YK_STD_YKN_PATH="' .. norm(path.join(root, "bin", "std_" .. arch_tag .. ".ykn")) .. '"'
                )
            end)
        target_end()
    end

    target("pure_aot_test")
        set_kind("binary")
        add_rules("yk.common")
        set_targetdir(yk_bin_dir())
        add_deps("ykrt_core")
        add_deps("pure_aot_mod_image", "yk_std_modules", "coroutine_test_images", { inherit = false })
        add_files("tests/pure_aot/pure_aot_host.c", "tests/coroutine/workflow.c")
        add_includedirs("include", "ykrt")
        on_load(function(target)
            local arch_tag = is_arch("arm64") and "arm64" or "x64"
            local plat = get_config("plat") or "windows"
            local mode = get_config("mode") or "debug"
            local root = path.join(os.projectdir(), "build", plat, arch_tag, mode)
            local function norm(p) return (path.translate(p):gsub("\\", "/")) end
            target:add("defines",
                'YK_CORO_DIR="' .. norm(path.join(root, "generated", "coroutine")) .. '"',
                'YK_STD_YKB_PATH="' .. norm(path.join(root, "bin", "std.ykb")) .. '"',
                'YK_PURE_AOT_YKN_PATH="' .. norm(path.join(root, "generated", "pure_aot_mod.ykn")) .. '"',
                'YK_STD_YKN_PATH="' .. norm(path.join(root, "bin", "std_" .. arch_tag .. ".ykn")) .. '"'
            )
        end)
    target_end()

    target("host_mod_images")
        set_kind("phony")
        add_deps("yani", "ykimage_support")
        on_build(function(target)
            import("core.project.depend")
            local arch_tag = is_arch("arm64") and "arm64" or "x64"
            local plat = get_config("plat") or "windows"
            local mode = get_config("mode") or "debug"
            local root = path.join(os.projectdir(), "build", plat, arch_tag, mode)
            local gen_dir = path.join(root, "generated")
            local lib_dir = path.join(root, "lib")
            local yani_exe = target:dep("yani"):targetfile()
            local support_obj = path.join(lib_dir, "ykimage_support_" .. arch_tag .. ".obj")
            local host_mod_yk = path.join(os.projectdir(), "tests", "host", "host_mod.yk")
            local init_panic_yk = path.join(os.projectdir(), "tests", "host", "host_init_panic.yk")
            local out_host = path.join(gen_dir, "host_mod.ykn")
            local out_panic = path.join(gen_dir, "host_init_panic.ykn")
            depend.on_changed(function()
                os.mkdir(gen_dir)
                os.vrunv(yani_exe, { "build", host_mod_yk, "--aot", "--target", arch_tag, "--out", gen_dir })
                os.vrunv(yani_exe, { "build", init_panic_yk, "--aot", "--target", arch_tag, "--out", gen_dir })
            end, { files = { host_mod_yk, init_panic_yk, yani_exe, support_obj }, values = { arch_tag, out_host, out_panic }, dependfile = out_host .. ".d" })
        end)
    target_end()

    local host_test_files = {
        "tests/host/host_tests.cpp", "tests/coroutine/workflow.c", "tests/host/c11_host_suite.c", "tests/host/load_instances_tests.cpp",
        "tests/host/hotswap_routing_tests.cpp", "tests/host/dev_candidates_tests.cpp", "tests/host/thread_binding_tests.cpp", "tests/host/space_access_tests.cpp",
        "tests/host/binding_contracts_tests.cpp", "tests/host/transactions_tests.cpp", "tests/host/retirement_tests.cpp", "tests/host/dev_saves_tests.cpp",
        "tests/host/execution_eligibility_tests.cpp", "tests/host/construction_tests.cpp", "tests/host/representation_tests.cpp", "tests/host/candidate_view_tests.cpp",
        "tests/host/concrete_tests.cpp", "tests/host/signatures_tests.cpp", "tests/host/artifacts_tests.cpp", "tests/host/dev_recovery_tests.cpp", "tests/host/coroutine_completion_tests.cpp",
        "tests/host/coroutine_scheduler_tests.cpp", "tests/host/coroutine_witness_tests.cpp", "tests/host/coroutine_execution_tests.cpp", "tests/host/coroutine_ffi_tests.cpp",
        "tests/host/coroutine_lifecycle_tests.cpp", "tests/host/coroutine_hotswap_tests.cpp", "tests/host/coroutine_structure_tests.cpp",
        "tests/host/hotswap_b_tests.cpp"
    }
    local function host_tests_on_load(target)
        local arch_tag = is_arch("arm64") and "arm64" or "x64"
        local plat = get_config("plat") or "windows"
        local mode = get_config("mode") or "debug"
        local root = path.join(os.projectdir(), "build", plat, arch_tag, mode)
        local gen_dir = path.join(root, "generated")
        local bin_dir = path.join(root, "bin")
        local function norm(p) return (path.translate(p):gsub("\\", "/")) end
        target:add("defines",
            'YK_CORO_DIR="' .. norm(path.join(gen_dir, "coroutine")) .. '"',
            'YK_HOST_MOD_PATH="' .. norm(path.join(os.projectdir(), "tests", "host", "host_mod.yk")) .. '"',
            'YK_HOST_MOD_YKN_PATH="' .. norm(path.join(gen_dir, "host_mod.ykn")) .. '"',
            'YK_HOST_INIT_PANIC_YKN_PATH="' .. norm(path.join(gen_dir, "host_init_panic.ykn")) .. '"',
            'YK_YANI_EXE_PATH="' .. norm(path.join(bin_dir, "yani.exe")) .. '"',
            'YK_STD_YKB_PATH="' .. norm(path.join(bin_dir, "std.ykb")) .. '"',
            'YK_STD_YKN_PATH="' .. norm(path.join(bin_dir, "std_" .. arch_tag .. ".ykn")) .. '"',
            'YK_EXT_TEST_DIR="' .. norm(path.join(root, "ext_test_dll")) .. '"',
            'YK_EXT_ISO_A_DIR="' .. norm(path.join(root, "ext_iso_a")) .. '"',
            'YK_EXT_ISO_B_DIR="' .. norm(path.join(root, "ext_iso_b")) .. '"'
        )
    end

    target("host_tests")
        set_kind("binary")
        add_rules("yk.common")
        set_targetdir(yk_bin_dir())
        add_deps("ykdev", "ykc", "ykrt_vm", "ykrt_core")
        add_deps("host_mod_images", "coroutine_test_images", "yk_std_modules", "yani", "yk_plugin_context", "yk_ext_test", "yk_ext_iso_a", "yk_ext_iso_b", { inherit = false })
        add_files(table.unpack(host_test_files))
        add_includedirs("include", "tests/host", "ykdev", "ykrt")
        on_load(host_tests_on_load)
    target_end()

    -- 编译器本体插桩，直接复用正式源清单和前端单测。运行时与 CLI 使用普通版
    target("ykc_tests_asan")
        set_kind("binary")
        set_default(false)
        add_rules("yk.common")
        set_targetdir(yk_bin_dir())
        add_deps("ykrt_vm", "ykrt_core")
        add_deps("yk_std_modules", "yani", "yani_host", { inherit = false })
        yk_compiler_sources()
        yk_frontend_suite()
        yk_asan_host()
        -- 窄字串与宽字串带红区后可能被折叠到同一地址，关闭 ICF 保留全局对象检查
        local tc = get_config("toolchain") or "clang-cl"
        local linker = (tc == "llvm" or tc == "clang") and "-Wl," or ""
        add_ldflags(linker .. "/OPT:NOICF", linker .. "/STACK:16777216", { force = true })
    target_end()

    -- 完整 host_tests 的 AddressSanitizer 版本：运行时核心、VM 与开发服务插桩，编译器库未插桩混链（xmake test-all 常驻执行）
    target("host_tests_asan")
        set_kind("binary")
        set_default(false)
        add_rules("yk.common")
        set_targetdir(yk_bin_dir())
        add_deps("ykc")
        add_deps("host_mod_images", "coroutine_test_images", "yk_std_modules", "yani", "yk_plugin_context", "yk_ext_test", "yk_ext_iso_a", "yk_ext_iso_b", { inherit = false })
        yk_asan_host()
        add_files(table.unpack(host_test_files))
        add_files("ykrt/core/*.c|image_support.c|coro.c|task_tree.c|completion.c|timer.c", "ykrt/vm/*.c", "ykdev/dev_session.cpp")
        -- 故障注入只作用于本测试目标的任务、凭据与定时器
        add_files("ykrt/core/coro.c", "ykrt/core/task_tree.c", "ykrt/core/completion.c", "ykrt/core/timer.c", {forceincludes = {"coroutine_allocation.h"}})
        add_defines("YK_CORO_TEST_ALLOCATIONS")
        add_includedirs("include", "tests/host", "ykdev", "ykc", "ykrt")
        add_syslinks("user32", "bcrypt", "psapi", "shell32")
        -- 与未插桩的 ykc.lib 混链：关闭 MSVC STL 容器注解，避免 /failifmismatch
        add_defines("_DISABLE_STRING_ANNOTATION=1", "_DISABLE_VECTOR_ANNOTATION=1", "_DISABLE_OPTIONAL_ANNOTATION=1", "_DISABLE_STL_ANNOTATION=1")
        -- 只检查堆与栈：混链时字符串字面量的 COMDAT 合并会让全局变量红区误报
        add_cxflags("-mllvm -asan-globals=0", { force = true })
        on_load(host_tests_on_load)
    target_end()
end


-- 自定义任务：clang-format 检查（原 cmake/CheckFormat.cmake）
task("format-check")
    set_menu {
        options = {},
        usage = "xmake format-check",
        description = "Check C/C++ code formatting with clang-format",
    }
    on_run(function()
        import("lib.detect.find_program")
        local cf = nil
        local env_dir = os.getenv("YANI_LLVM_DIR")
        if env_dir and #env_dir > 0 then
            local cand_bin = path.join(env_dir, "bin", "clang-format.exe")
            local cand_flat = path.join(env_dir, "clang-format.exe")
            if os.isfile(cand_bin) then
                cf = cand_bin
            elseif os.isfile(cand_flat) then
                cf = cand_flat
            end
        end
        if not cf then
            for _, dir in ipairs((os.getenv("PATH") or ""):split(";", { plain = true })) do
                if #dir > 0 and os.isfile(path.join(dir, "clang-format.exe")) and os.isfile(path.join(dir, "lld-link.exe")) then
                    cf = path.join(dir, "clang-format.exe")
                    break
                end
            end
        end
        if not cf then
            cf = find_program("clang-format")
        end
        assert(cf, "clang-format not found")
        local patterns = {
            "include/**.h", "include/**.hpp",
            "ykrt/**.h", "ykrt/**.c",
            "ykc/**.h", "ykc/**.hpp", "ykc/**.cpp",
            "ykdev/**.h", "ykdev/**.hpp", "ykdev/**.cpp",
            "cli/**.h", "cli/**.hpp", "cli/**.c", "cli/**.cpp",
            "tests/**.h", "tests/**.hpp", "tests/**.c", "tests/**.cpp",
        }
        local files = {}
        for _, pat in ipairs(patterns) do
            for _, f in ipairs(os.files(path.join(os.projectdir(), pat))) do
                table.insert(files, f)
            end
        end
        if #files == 0 then
            print("No C/C++ files found to check")
            return
        end
        local args = { "--dry-run", "--Werror" }
        for _, f in ipairs(files) do
            table.insert(args, f)
        end
        os.vrunv(cf, args)
        cprint("${color.success}clang-format check passed (" .. tostring(#files) .. " files)")
    end)
task_end()

-- 自定义任务：一键运行常规模式与 YK_GC_STRESS=1 压力模式全套测试
task("test-all")
    set_menu {
        options = {},
        usage = "xmake test-all",
        description = "Run yk_tests, pure_aot_test, and host_tests in normal and YK_GC_STRESS=1 modes, then host_tests under AddressSanitizer",
    }
    on_run(function()
        import("core.project.config")
        import("core.project.project")
        config.load()
        local yk_tests = project.target("yk_tests")
        local pure_aot = project.target("pure_aot_test")
        local host_tests = project.target("host_tests")
        local yani = project.target("yani")
        local yani_host = project.target("yani_host")
        local ext_dll = project.target("yk_ext_test")

        local cases_dir = path.join(os.projectdir(), "tests", "cases")
        local yk_args = {
            "--yani", yani:targetfile(),
            "--yani-host", yani_host:targetfile(),
            "--cases", cases_dir,
            "--ext-dll", ext_dll:targetfile(),
            "--aot",
        }

        local plugin_args = {"-NoProfile", "-ExecutionPolicy", "Bypass", "-File", path.join(os.projectdir(), "tests", "plugins.ps1"), "-Bin", path.directory(yani:targetfile())}
        local contexts = path.join(os.projectdir(), "tests", "m6ex2", "contexts")
        local suites = {
            { name = "generic contexts (VM)", exe = yani:targetfile(), args = {"run", contexts}, stress = false },
            { name = "generic contexts (AOT)", exe = yani:targetfile(), args = {"run", contexts, "--aot"}, stress = false },
            { name = "generic contexts (VM, YK_GC_STRESS=1)", exe = yani:targetfile(), args = {"run", contexts}, stress = true },
            { name = "generic contexts (AOT, YK_GC_STRESS=1)", exe = yani:targetfile(), args = {"run", contexts, "--aot"}, stress = true },
            { name = "plugins", exe = "powershell.exe", args = plugin_args, stress = false },
            { name = "plugins (YK_GC_STRESS=1)", exe = "powershell.exe", args = plugin_args, stress = true },
            { name = "yk_tests", exe = yk_tests:targetfile(), args = yk_args, stress = false },
            { name = "yk_tests (YK_GC_STRESS=1)", exe = yk_tests:targetfile(), args = yk_args, stress = true },
            { name = "pure_aot_test", exe = pure_aot:targetfile(), args = {}, stress = false },
            { name = "pure_aot_test (YK_GC_STRESS=1)", exe = pure_aot:targetfile(), args = {}, stress = true },
            { name = "host_tests", exe = host_tests:targetfile(), args = {}, stress = false },
            { name = "host_tests (YK_GC_STRESS=1)", exe = host_tests:targetfile(), args = {}, stress = true },
        }

        for _, name in ipairs({ "coroutine_cpp_host", "coroutine_cpp_aot" }) do
            local exe = project.target(name):targetfile()
            table.insert(suites, { name = name, exe = exe, args = {}, stress = false })
            table.insert(suites, { name = name .. " (YK_GC_STRESS=1)", exe = exe, args = {}, stress = true })
        end
        for _, s in ipairs(suites) do
            cprint("${color.cyan}==> Running %s ...", s.name)
            local envs = { YK_GC_STRESS = s.stress and "1" or "0" }
            os.execv(s.exe, s.args, { envs = envs })
            cprint("${color.success}==> Passed %s", s.name)
        end

        -- 完整 host_tests 在 AddressSanitizer 下常驻执行（非默认构建目标，按需构建）
        local host_asan = project.target("host_tests_asan")
        cprint("${color.cyan}==> Building host_tests (AddressSanitizer) ...")
        local by_group = os.getenv("YK_ASAN_GROUPS") == "1"
        local build_args = {"build", "-P", os.projectdir()}
        if by_group then
            table.insert(build_args, "-j")
            table.insert(build_args, "1")
        end
        table.insert(build_args, "host_tests_asan")
        table.insert(build_args, "coroutine_cpp_host_asan")
        os.execv("xmake", build_args)
        local cpp_asan = project.target("coroutine_cpp_host_asan")
        for _, stress in ipairs({ "0", "1" }) do
            os.execv(cpp_asan:targetfile(), {}, {envs = {YK_GC_STRESS = stress}})
            cprint("${color.success}==> Passed C++ coroutine host (AddressSanitizer, YK_GC_STRESS=%s)", stress)
        end
        cprint("${color.cyan}==> Running host_tests (AddressSanitizer) ...")
        if by_group then
            -- 低提交内存主机使用宿主测试自身的注册表，每组独立进程，无额外用例清单
            local groups = os.iorunv(host_asan:targetfile(), {"--list"})
            assert(groups and groups:find("%S"), "Cannot list host groups")
            for group in groups:gmatch("%S+") do
                cprint("${color.cyan}==> ASan host group: %s", group)
                os.execv(host_asan:targetfile(), {"--only", group})
            end
        else
            os.execv(host_asan:targetfile(), {})
        end
        cprint("${color.success}==> Passed host_tests (AddressSanitizer)")
        cprint("${color.success}All test suites passed in normal, YK_GC_STRESS=1 and AddressSanitizer modes!")
    end)
task_end()
