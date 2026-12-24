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

## 宿主分组

`host_tests` 不带参数时运行主段和全部分组。主段含 C11 / C++20、原生回调、混跑及异常退出子进程。其余组名对应 [host/](host/) 下将连字符换成下划线的 `*_tests.cpp`。

| 领域 | 组名 |
| --- | --- |
| 嵌入与空间 | main、load-instances、thread-binding、space-access、binding-contracts、signatures |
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

## 协程原型

M7.0 的协程底座暂在 Linux AArch64 单独验证，不属于上述入口。目标、命令与替身范围见[协程底座验证](coroutine/README.md)。

## 性能采样

在未设置 `YK_GC_STRESS` 的 x64 Release 环境运行 `xmake build yk_bench`，再执行 [./tests/bench.ps1](bench.ps1)。比较同机同配置的三进程中位数。编译阶段以毫秒计，峰值工作集以字节计。

## 旧产物

[fixtures/](fixtures/) 按字节码主版本、适用的运行时 ABI 和场景归档。每组 README 保留来源、生成说明和原有摘要。旧提交号见[历史提交对照](../docs/proj/m6.md#历史提交对照)。历史样本及其配套源码保持原始字节。首代包与错配切片见 [归档测试](unit/test_archives.cpp)，其余版本的文件、内存装载和热替换拒绝见[宿主产物测试](host/artifacts_tests.cpp)。迁移依据见 [B8-11](../docs/adr/batch8/11：强契约产物的版本迁移.md)。
