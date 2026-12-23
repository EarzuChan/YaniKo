# YaniKo

> 注：本文件为占位的草稿版本，之后会细写。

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

## 仓库结构与当前进度

- `include/yaniko/`：公开纯 C11 头文件（运行时嵌入接口 `runtime.h`、C11 声明式绑定宏 `bind.h`、编译器接口 `compiler.h`、插件接口 `plugin.h`、热更新编排接口 `dev.h`、AOT 支撑头 `aot.h`）及 C++20 强类型绑定封装 `bind.hpp`
- `ykc/`：编译器前端（词法、语法、类型检查、双宇宙泛型实例化与按需 `TypeWitness`、Typed HIR 插件宿主与内联）、LIR 降级、字节码与 C11 双后端、无源码 `.yklib` 归档序列化与消费
- `ykdev/`：开发期目录监视、后台增量重编译、兼容性判定与安全点热替换编排
- `ykrt/core/`：核心运行时（`YkSpace`、精确标记-清除 GC、宿主双向契约校验与三阶段装载、`.ykn` PE 装载器、`.yklib` 提取器、`@External` 动态绑定与 512 槽只读静态原生回调短桩），可不带解释器与编译器单独链接
- `ykrt/vm/`：可选的寄存器字节码解释器、`.ykb` 完备结构校验加载器与安全点多模块热替换
- `cli/`：`yani` 命令行工具（`run` / `run --watch` / `build` / `pack` / `test`）与 `yani-host` 最小宿主壳
- `tests/`：单元测、纯 C11 仅链 `ykrt_core` 宿主测试、纯 C11 与 C++20 双模混跑/热替换/`.yklib` 宿主测试及 `.yk` 双模一致性用例集

**当前状态**　M1 至 M4、M4ex 系列、[M5pre](docs/proj/m5pre.md) 和 [M5 编译器插件系统与测试框架](docs/proj/m5.md) 已完成。[M6 宿主嵌入与兼容热替换](docs/proj/m6.md#m6-整改与复验) 正在整改，尚未通过验收。正式无源码库分发由 [M6ex](docs/proj/m6ex.md) 独立验收。各阶段目标见[路线图](docs/proj/ROADMAP.md)。

## 构建与测试

仓库使用 `xmake` + `clang-cl` / LLVM 构建：

```powershell
xmake f -m debug -a x64
xmake
xmake test-all
xmake format-check
```

## 插件与测试

`run`、`build` 和 `test` 支持重复指定 `--plugin=<path.dll>`，从左到右执行。DLL 以原生代码在编译进程内运行，只加载你信任的插件。接口与示例见 [plugin.h](include/yaniko/plugin.h)、[上下文插件](tests/plugins/context.c) 和 [短路插件](tests/plugins/guard.c)。

```powershell
$bin = "build/windows/x64/debug/bin"
& "$bin/yani.exe" run "--plugin=$bin/yk_plugin_context.dll" "--plugin=$bin/yk_plugin_guard.dll" tests/plugins/order.yk
& "$bin/yani.exe" test tests/plugins/suite
```

第一个示例预期退出码为 54。第二个示例刻意让中间一项失败，VM 和 AOT 均应报告 2/3，进程返回 1。自己的项目中，在[清单](tests/plugins/suite/yaniko.module.yaml)里显式依赖 [test](test/)，再用 `import test.*` 和 `@Test` 标记无参数、非泛型、返回 Unit 的顶层函数。测试共享各自模式的模块状态。发现插件按模块、命名空间及声明名识别框架注解。当前 ABI 版本为：运行时 ABI 28、字节码格式 11.0、编译器 ABI 1、开发热更新 ABI 1、插件 ABI 7、`.yklib` 容器格式 v1；旧插件、旧 `.ykb`（`10.x` 及更早）、旧 `.ykn` 映像（ABI 27 及更早）与包内混装旧产物的 `.yklib` 须用当前工具链重新构建或重新打包。

## 文档导航

- 语言规范与码风：[docs/LANG.md](docs/LANG.md)
- 系统架构与模块边界：[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)
- 里程碑与路线图：[docs/proj/ROADMAP.md](docs/proj/ROADMAP.md)
- 文档维护规范：[docs/README.md](docs/README.md)
