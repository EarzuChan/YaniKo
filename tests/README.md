# 测试指南

在仓库根目录使用 Windows PowerShell，准备好 xmake、clang-cl、clang、lld-link、llvm-nm 和 Visual Studio C++ 工具链。

```powershell
xmake f -a x64 -m release
xmake build -r
xmake test-all
xmake format-check
```

完整入口依次在常规与 `YK_GC_STRESS=1` 下运行各套件，最后构建并运行宿主 ASan。单测通过 `YK_TEST` 注册。新增翻译单元须加入 [xmake.lua](../xmake.lua)。[双后端运行器](runner/case_runner.cpp)递归发现 `cases/` 中的 `.yk`，核对同名预期输出和退出码，覆盖 VM、AOT 文件与内存装载。纯 AOT 宿主只链接 core。

## 快速回归

```powershell
$bin = "build/windows/x64/release/bin"
& "$bin/yk_tests.exe" --only witness
& ./tests/plugins.ps1 -Bin $bin
& "$bin/pure_aot_test.exe"
& "$bin/host_tests.exe" --list
& "$bin/host_tests.exe" --only hotswap-b
```

单测按名称子串筛选。插件入口覆盖加载顺序、诊断、测试发现及混跑，再分别验证传播、语义、绑定与跨模块依赖。部分夹具刻意失败，应以脚本校验的返回值和诊断为准。

Windows PowerShell 5.1 按本机代码页读取无 BOM 的脚本。在双字节代码页上，UTF-8 中文行注释末尾的字节可能与换行一起解码，导致下一行测试也落进注释。需要在 PowerShell 脚本里加中文说明时，参照[跨模块依赖测试](plugin-dependencies.ps1)使用 `<# ... #>` 块注释。

## 宿主分组

`host_tests` 不带参数时运行主段和全部分组。主段含 C11 / C++20、原生回调、混跑及异常退出子进程。其余组名对应 [host/](host/) 下将连字符换成下划线的 `*_tests.cpp`。

| 领域 | 组名 |
| --- | --- |
| 嵌入与空间 | main、load-instances、thread-binding、space-access、binding-contracts、signatures、concrete |
| 装载与生命周期 | artifacts、construction、representation、execution-eligibility、retirement |
| 热替换与回滚 | hotswap-b、hotswap-routing、transactions、candidate-view |
| 开发服务 | dev-candidates、dev-saves、dev-recovery |

`host_tests_asan` 插桩覆盖宿主测试、core、VM 和开发服务，链接未插桩的编译器库。优先单进程运行。Windows 提交内存不足时可按注册表分进程运行。

```powershell
xmake build host_tests_asan
$asan = "$bin/host_tests_asan.exe"
$groups = & $asan --list
if ($LASTEXITCODE -or !$groups) { throw "Cannot list host groups" }
foreach ($group in $groups) {
    & $asan --only $group
    if ($LASTEXITCODE) { throw "Failed host group $group" }
}
```

## 协程与挂起

[前端](unit/test_suspend_frontend.cpp)和[共用降级](unit/test_coroutine_lowering.cpp)检查源码、改写后的 HIR、跨挂起布局及字节码反例。[脚本用例](cases/coroutines/)覆盖挂起入口、嵌套作用域、泛型结果与取消退出码。

[贯穿脚本](coroutine/coro_ui/src/Ui.yk)由 [C11](coroutine/workflow.c) 和 [C++20](coroutine/workflow.cpp) 两份宿主分别驱动。两者仅使用公开 SDK，均覆盖纯 VM、纯 AOT 和两种混跑方向。`pure_aot_test` 和 `coroutine_cpp_aot` 只链接 core。

| 组 | 核验重点 |
| --- | --- |
| [coroutine-workflow](coroutine/workflow.c) | 原线程交还宿主，工作线程投递，结构化下载与超时，默认循环与宿主分步恢复或取消 |
| [coroutine-structure](host/coroutine_structure_tests.cpp) | 作用域、多人等待、跨树传播、等待环、首个失败、清理与结果回收 |
| [coroutine-ffi](host/coroutine_ffi_tests.cpp) | 真实 DLL 跨挂起实参求值、数组元素写回、切片别名、临时字符串与取消 |
| [coroutine-execution](host/coroutine_execution_tests.cpp) | 实参、清理、可变接收者、跨模块接口默认体、插件、对齐、GC、长调用链和恢复后的源码栈 |
| [coroutine-lifecycle](host/coroutine_lifecycle_tests.cpp) | 分配失败、亲和性、运行中取消、带任务关闭 |
| [coroutine-completion](host/coroutine_completion_tests.cpp) | 先完成、重复、迟到、并发投递与凭据归还 |
| [coroutine-scheduler](host/coroutine_scheduler_tests.cpp) | 可控时钟、等时顺序、异步结果与泛型实参、挂起闭包、[标量取值](coroutine/coro_scalars.yk)、实参保活与签名误用 |
| [coroutine-witness](host/coroutine_witness_tests.cpp) | 类型上下文与嵌套实参在原模块退役后的有效性 |
| [coroutine-hotswap](host/coroutine_hotswap_tests.cpp) | VM 和开发服务最终安全点、候选初始化与任务变更、排队闭包、待取结果、分派槽、外部工厂、单例状态、依赖解除及重试 |

```powershell
$bin = "build/windows/x64/release/bin"
xmake build -j 1 yk_tests host_tests pure_aot_test coroutine_cpp_host coroutine_cpp_aot
& "$bin/coroutine_cpp_host.exe"
& "$bin/coroutine_cpp_aot.exe"
& "$bin/yk_tests.exe" --only suspend
& "$bin/yk_tests.exe" --only local_class_enclosing_this_growth_safety
& "$bin/pure_aot_test.exe"
$groups = & "$bin/host_tests.exe" --list
foreach ($group in $groups) {
    if ($group -like 'coroutine-*') {
        & "$bin/host_tests.exe" --only $group
        if ($LASTEXITCODE) { throw "Failed host group $group" }
    }
}
```

低提交内存主机可在独立 PowerShell 会话中使用下列配置。`test-all` 先跑常规和 GC 压力矩阵，再逐组启动 ASan 宿主。单进程和分组模式使用相同的宿主注册表，包含 `main`。设定较小的隔离区和分配栈深度会缩短可追溯窗口。

```powershell
$bin = "build/windows/x64/release/bin"
$env:ASAN_OPTIONS = 'quarantine_size_mb=8:malloc_context_size=1'
$env:YK_ASAN_GROUPS = '1'
xmake build -j 1
xmake test-all
xmake build -j 1 ykc_tests_asan
& "$bin/ykc_tests_asan.exe"
```

`coroutine_cpp_host_asan` 对 C++20 独立宿主、core 和 VM 一同插桩，在常规与强制 GC 下各验证四种模块组合。纯 AOT 宿主的链接隔离由 `coroutine_cpp_aot` 单独检查。

`host_tests_asan` 检查堆与栈，混链时关闭全局红区。该目标仅在编译 `coro.c`、`task_tree.c`、`timer.c` 和 `completion.c` 时替换分配入口。`coroutine-completion`、`coroutine-scheduler` 和 `coroutine-structure` 三组逐次模拟凭据登记、任务创建、任务树记录与定时堆扩容时的分配失败，检查所有权、重试与回收计数。

`ykc_tests_asan` 独立插桩编译器及前端、泛型和协程单测，启用全局检查，链接常规运行时。CLI 子进程与独立生成的原生映像都不计入插桩覆盖。要对协程组叠加压力，可设 `$env:YK_GC_STRESS = '1'` 后把上面循环中的程序换为 `host_tests_asan.exe`。

### ARM64 交叉验证

准备 VS 的 ARM64 库及已构建的 x64 Release 工具。在独立步骤切换构建配置，完成后恢复 x64。不要与同工作树的测试并行。构建会检查 core 的未定义符号。再由 x64 工具生成 ARM64 协程映像，核对机器类型、空导入表和唯一导出 `yk_get_module_desc`。交叉构建不覆盖 ARM64 执行。

```powershell
try {
    xmake f -p windows -a arm64 -m release -y
    if ($LASTEXITCODE) { throw "ARM64 configuration failed" }
    xmake build -j 1
    if ($LASTEXITCODE) { throw "ARM64 build failed" }
    xmake build -j 1 coroutine_bench artifact_compat yk_bench
    if ($LASTEXITCODE) { throw "ARM64 probe build failed" }
} finally {
    xmake f -p windows -a x64 -m release -y
}
$bin = "build/windows/x64/release/bin"
$out = "build/windows/arm64/release/generated/coroutine"
New-Item -ItemType Directory -Force -Path $out | Out-Null
& "$bin/yani.exe" build tests/coroutine/coro_ui --aot --target arm64 --out $out
& "$bin/yani.exe" build tests/coroutine/bench/task_tree --aot --target arm64 --out $out
& "$bin/yani.exe" build tests/cases/coroutines/Structured.yk --aot --target arm64 --out $out
& "$bin/yani.exe" build tests/coroutine/coro_host.yk --aot --target arm64 --out $out
& "$bin/yani.exe" build tests/coroutine/coro_scalars.yk --aot --target arm64 --out $out
& "$bin/yani.exe" build tests/coroutine/coro_ffi.yk --aot --target arm64 --out $out
& "$bin/yani.exe" build tests/coroutine/coro_trace.yk --aot --target arm64 "--plugin=./$bin/yk_plugin_guard.dll" "--plugin=./$bin/yk_plugin_context.dll" --out $out
& "$bin/yani.exe" build std --aot --target arm64 --out "$out/std_arm64.ykn"
Get-ChildItem "$out/*.ykn" | ForEach-Object {
    & llvm-readobj --file-headers --coff-imports --coff-exports $_.FullName
}
```

## 运行期具体类型

`xmake test-all` 在常规和 GC 压力模式下分别运行 [contexts](m6ex2/contexts/src/Contexts.yk) 的 VM 和 AOT 用例。宿主组 `concrete` 检查身份、投影、失败重试、回滚和合成数组升级。`signatures` 包括 C11、C++20 双向传值和错参反例。冻结的 [12.0 与 ABI 29](fixtures/ykb12_abi29_context/README.md) 样本用于拒绝旧产物。

[同机采样](m6ex2/Run.ps1) 默认从签收点 `5266e64` 导出基线，在独立目录串行构建。保留同一配置的工具时可传 `-BaselineProject` 和 `-SkipBuild`。日志在 `build/m6ex2-final`，不要同时运行其他构建、测试或性能采样。

```powershell
& ./tests/m6ex2/Run.ps1 -Rounds 3
```

## 性能采样

在未设置 `YK_GC_STRESS` 的 x64 Release 环境运行 `xmake build yk_bench`，再执行 [./tests/bench.ps1](bench.ps1)。比较同机同配置的三进程中位数。编译阶段以毫秒计，峰值工作集以字节计。

[协程采样](coroutine/bench.ps1)覆盖普通调用、同步完成、让出、等待、取消、GC 和驻留内存。加上 `-IncludeCompiler` 可比较同一模板生成的 51 层普通调用、挂起调用和链尾让出，并运行编译器基准。`-StructuredOnly` 单独测量深链和扇出，并在同一空间每轮交替执行 256 个子任务。默认复用 4 096 轮，每 64 轮强制收集并核对存活对象与字节数。采样时请停掉其他构建和压力测试。

```powershell
xmake build -j 1 coroutine_bench yk_bench
& ./tests/coroutine/bench.ps1 -Runs 5 -IncludeCompiler
& ./tests/coroutine/bench.ps1 -Runs 5 -StructuredOnly
& ./tests/coroutine/bench.ps1 -Runs 1 -StructuredOnly -RepeatRounds 262144
```

## 产物兼容性

[兼容性检查](coroutine/compat.ps1)验证同版重建与热替换、跨版双向拒绝、包内旧产物及下游重编诊断、生成 C 的版本断言、支持对象误配与[旧普通及挂起产物](fixtures/ykb13_abi30_suspend/README.md)、[旧入口](fixtures/ykb14_abi31_entry/README.md)及 [M7 的隐式内部成员](fixtures/ykb15_abi32_visibility/README.md)的重建提示。

另测挂起入口与标准库混跑、无源码泛型结果及篡改入口标记。用四种 VM / AOT 配对检查普通和挂起回调的可空位置、接收者及嵌套实参，并验证变长参数不能改成普通列表形参。

在独立工作树构建基线版本（`c04a2f1`，字节码 15.0 与运行时 ABI 32）的 x64 Release 工具链，保留该工作树的头文件、标准库产物和映像支持对象。在当前工作树运行以下命令，`$old` 指向基线构建的 bin 目录。

```powershell
xmake build -j 1 artifact_compat yani yani_host yk_std_modules
& ./tests/coroutine/compat.ps1 -BaselineBin $old
```

### 旧产物

[历史样本](fixtures/)按字节码版本分目录保存，生成说明见各目录的 README。宿主组 `artifacts` 检查冷装载与热替换，[归档测试](unit/test_archives.cpp)检查包内旧产物。复跑时保留原始字节，避免用当前工具链覆盖样本。
