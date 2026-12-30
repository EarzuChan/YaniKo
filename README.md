# YaniKo

YaniKo 是一门目前暂面向 64 位 Windows（`x64` / `ARM64`）的轻量、静态类型、可嵌入编程语言，语法受 Kotlin 启发，源码后缀为 `.yk`（俗称 YaniKode）。

YaniKo 代码运行在宿主创建的运行时空间（`YkSpace`）中：开发期编译为字节码（`.ykb`）解释执行，零外部工具链依赖，支持快速迭代与安全点热替换；发布期转译为 C11 并经外部 Clang + `lld-link`（Windows-MSVC target）编译链接为零系统导入的原生模块映像（`.ykn`），由宿主在运行时从文件或内存字节直接装载。`yani pack` 与 `.yklib` 格式 1 目前为实验功能。

## 核心特点

- **致敬经典 Kotlin 体验**：作用域方法、扩展方法/属性、接收器、尾随 Lambda 等特性，必须支持
- **双模同构与混跑**：`.ykb` 字节码与 `.ykn` 原生映像共享同一套对象布局、精确 Shadow Stack GC 与空间接口，同一空间内可双向传递并互调闭包。
- **值与引用双宇宙 + 真泛型**：兼顾堆上 GC 管理的 `class` 与栈/内联平铺的值类型 `struct`、带负载 `enum`；泛型对值类型零装箱特化，对引用类型共享代码。
- **空安全与无异常错误处理**：编译期区分 `T` 与 `T?`；可预期失败用 `T?` 或代数类型 `Result<T, E>`（共用 `?.`、`?:`、`!!` 与后缀 `?` 提前返回），程序缺陷用 `panic` 按空间边界安全回卷。
- **直接原生互操作**：既支持宿主经纯 C11（`runtime.h` + `bind.h`）或 C++20（`bind.hpp`）声明双向契约、注册 `@Native` 函数与顶层 `@Native val`、合法构造 `class` 实例及包装 `NativeHandle` 资源，也支持在显式开启外部能力的空间内用 `@External` 与 `std.ffi.NativeCallback` 免胶水直调 Win32 / 外部 C DLL 及原生回调。

```yaniko
fun main() {
    println("Hello, YaniKo!")
}
```

也可以直接运行协程。保存为 `answer.yk`，用 `yani run answer.yk` 或 `yani run --aot answer.yk` 运行，两者都输出 `42`。

```yaniko
import std.coroutines.*

suspend fun main() {
    coroutineScope {
        val first = async {
            delay(10L)
            40
        }
        val second = async { 2 }
        println(first.await() + second.await())
    }
}
```

[结构化任务](docs/LANG.md#74-协程与挂起)在同一线程协作执行。离开作用域前会等子任务全部结束。`yani` 与 `yani-host` 自动驱动挂起入口。嵌入式宿主也可以用 [C11](tests/coroutine/workflow.c) 或 [C++20](tests/coroutine/workflow.cpp) 接管事件循环、接收异步结果和取消任务。

## 仓库结构与当前进度

- `include/yaniko/`：公开纯 C11 头文件（运行时嵌入接口 `runtime.h`、C11 声明式绑定宏 `bind.h`、编译器接口 `compiler.h`、插件接口 `plugin.h`、热更新编排接口 `dev.h`、AOT 支撑头 `aot.h`）及 C++20 强类型绑定封装 `bind.hpp`
- `ykc/`：编译器前端（词法、语法、类型检查、泛型实例化、共享证明与按需类型上下文、Typed HIR 插件宿主与内联）、LIR 降级、字节码与 C11 双后端、无源码 `.yklib` 归档序列化与消费
- `ykdev/`：开发期目录监视、后台增量重编译、兼容性判定与安全点热替换编排
- `ykrt/core/`：核心运行时（`YkSpace`、精确标记-清除 GC、宿主双向契约校验与三阶段装载、`.ykn` PE 装载器、`.yklib` 提取器、`@External` 动态绑定与 512 槽只读静态原生回调短桩），可不带解释器与编译器单独链接
- `ykrt/vm/`：可选的寄存器字节码解释器、`.ykb` 完备结构校验加载器与安全点多模块热替换
- `cli/`：`yani` 命令行工具（`run` / `run --watch` / `build` / `pack` / `test`）与 `yani-host` 最小宿主壳
- `tests/`：单元测、纯 C11 仅链 `ykrt_core` 宿主测试、纯 C11 与 C++20 双模混跑/热替换/`.yklib` 宿主测试及 `.yk` 双模一致性用例集

[M6 宿主嵌入与兼容热替换](docs/proj/m6.md)、[M7.0-B 无栈协程原型](docs/proj/m7.md)和 [M6ex2 运行期具体类型与泛型共享重构](docs/proj/m6ex2.md)均已签收。

[M7](docs/proj/m7.md) 已签收，包含 [M7.1 协程语言与宿主运行时](docs/proj/m7/integration.md)和 [M7.2 结构化任务、标准库与挂起入口](docs/proj/m7/structured.md)。[M7ex1 语言语义与类型系统一致性修复](docs/proj/m7ex1.md) 已签收。正式无源码分发由 [M6ex](docs/proj/m6ex.md) 单独验收。

## 构建与测试

仓库使用 `xmake` + `clang-cl` / LLVM 构建：

```powershell
xmake f -m release -a x64
xmake
xmake test-all
xmake format-check
```

完整验证包括常规、GC 压力和宿主 AddressSanitizer。按域运行、性能采样与历史产物来源见[测试指南](tests/README.md)。

## 插件与测试

`run`、`build` 和 `test` 支持重复指定 `--plugin=<path.dll>`，从左到右执行。DLL 以原生代码在编译进程内运行，只加载你信任的插件。接口与示例见 [plugin.h](include/yaniko/plugin.h)、[上下文插件](tests/plugins/context.c) 和 [短路插件](tests/plugins/guard.c)。

```powershell
$bin = "build/windows/x64/release/bin"
& "$bin/yani.exe" run "--plugin=$bin/yk_plugin_context.dll" "--plugin=$bin/yk_plugin_guard.dll" tests/plugins/order.yk
& "$bin/yani.exe" test tests/plugins/suite
```

第一个示例预期退出码为 54。第二个示例刻意让中间一项失败，VM 和 AOT 均应报告 2/3，进程返回 1。自己的项目中，在[清单](tests/plugins/suite/yaniko.module.yaml)里显式依赖 [test](test/)，再用 `import test.*` 和 `@Test` 标记同步、无参数、非泛型、返回 Unit 的顶层函数。测试共享各自模式的模块状态。发现插件按模块、命名空间及声明名识别框架注解。

[M7ex1](docs/proj/m7ex1.md) 起声明默认 `public`。迁移旧源码时，给需要保持模块内部可见的声明补上 `internal`，包括成员和主构造属性。

当前运行时 ABI 为 33，字节码格式为 16.0。编译器 ABI 1、开发热更新 ABI 1、插件 ABI 7 和 `.yklib` 容器格式 v1 保持不变。旧 `.ykb`、旧 `.ykn`、协程实验产物与包含旧契约的 `.yklib` 均须从源码重新构建或打包。

## 文档导航

- 语言规范与码风：[docs/LANG.md](docs/LANG.md)
- 系统架构与模块边界：[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)
- 里程碑与路线图：[docs/proj/ROADMAP.md](docs/proj/ROADMAP.md)
- 文档维护规范：[docs/README.md](docs/README.md)
