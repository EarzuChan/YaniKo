-- 协程底座的 Linux 验证目标：仅在 linux 平台配置下存在，均不参与默认构建
-- 真实编译 ykc、ykrt/core、ykrt/vm 与 ykrt/coro；只有 PE 映像装载与原生回调蹦床使用替身
if not is_plat("linux") then
    return
end

local root = os.projectdir()

local function gen_dir()
    return path.join(root, "build", "linux", is_arch("arm64", "aarch64", "arm64-v8a") and "arm64" or "x64", get_config("mode") or "debug", "generated")
end

local fixtures = { "prims", "relay", "flow", "bench" }
local linked_modules = { "std", "coro_prims", "coro_relay", "coro_flow", "coro_bench" }

rule("yk.linux_verification")
    on_load(function(target)
        target:set("default", false)
        target:add("includedirs", path.join(root, "include"), path.join(root, "ykrt"), path.join(root, "tests", "coroutine", "linux"), path.join(root, "tests", "coroutine", "linux", "include"))
        target:add("syslinks", "pthread")
    end)
rule_end()

-- 真实运行时、协程层与平台后端
target("coroutine_runtime")
    set_kind("static")
    add_rules("yk.common", "yk.linux_verification")
    add_files(path.join(root, "ykrt/core/*.c|image_support.c|pe_loader.c|callback_trampoline.c"))
    add_files(path.join(root, "ykrt/vm/*.c"), path.join(root, "ykrt/coro/*.c"), path.join(root, "ykrt/coro/platform/*.c"))
    add_files(path.join(root, "tests/coroutine/linux/*.c"))
    if is_arch("arm64", "aarch64", "arm64-v8a") then
        add_files(path.join(root, "ykrt/coro/platform/context_aarch64_sysv.S"))
    end
target_end()

target("coroutine_aot_gen")
    set_kind("binary")
    set_policy("build.fence", true)
    add_rules("yk.common", "yk.linux_verification")
    add_deps("yk_std_sources", "ykc", "coroutine_runtime")
    add_files(path.join(root, "tests/coroutine/aot_module_gen.cpp"))
    add_includedirs(path.join(root, "ykc"), path.join(root, "tests/coroutine"), gen_dir())
target_end()

-- 由真实 ykc 把标准库与夹具编译为 C11，并静态链接进验证程序
target("coroutine_aot_modules")
    set_kind("object")
    add_rules("yk.linux_verification")
    add_deps("coroutine_aot_gen", { inherit = false })
    set_warnings("none")
    on_load(function(target)
        for _, name in ipairs(linked_modules) do
            target:add("files", path.join(gen_dir(), name .. ".aot.c"), { always_added = true })
        end
        target:add("files", path.join(gen_dir(), "linked_modules.c"), { always_added = true })
    end)
    before_build(function(target)
        import("core.project.depend")
        local gen = target:dep("coroutine_aot_gen"):targetfile()
        local inputs = { gen }
        for _, name in ipairs(fixtures) do
            table.insert(inputs, path.join(root, "tests", "coroutine", "fixtures", name .. ".yk"))
        end
        depend.on_changed(function()
            os.vrunv(gen, { path.join(root, "tests", "coroutine", "fixtures"), gen_dir() })
        end, { files = inputs, dependfile = path.join(gen_dir(), "linked_modules.d") })
    end)
target_end()

local function verification_binary()
    set_kind("binary")
    add_rules("yk.common", "yk.linux_verification")
    add_deps("coroutine_aot_modules", "ykc", "coroutine_runtime")
    add_includedirs(path.join(root, "ykc"), path.join(root, "tests"), path.join(root, "tests/coroutine"), gen_dir())
    add_defines('YK_COROUTINE_FIXTURE_DIR="' .. path.join(root, "tests/coroutine/fixtures") .. '"')
    add_files(path.join(root, "tests/coroutine/script_host.cpp"))
end

target("coroutine_tests")
    verification_binary()
    add_files(path.join(root, "tests/coroutine/main.cpp"), path.join(root, "tests/coroutine/*_tests.cpp"))
    add_files(path.join(root, "tests/coroutine/linux/*_tests.cpp"))
    if is_arch("arm64", "aarch64", "arm64-v8a") then
        add_files(path.join(root, "tests/coroutine/linux/register_probe_aarch64.S"))
    end
target_end()

target("coroutine_benchmark")
    verification_binary()
    add_files(path.join(root, "tests/coroutine/benchmark.cpp"))
target_end()
