# YaniKo

> 注：本文件为占位的草稿版本，之后会细写。

YaniKo 是一门目前暂面向 64 位 Windows（`x64` / `ARM64`）的轻量、静态类型、可嵌入编程语言，语法受 Kotlin 启发，源码后缀为 `.yk`（俗称 YaniKode）。

YaniKo 代码运行在宿主创建的运行时空间（`YkSpace`）中：开发期编译为字节码（`.ykb`）解释执行，零外部工具链依赖，便于快速迭代与后续热替换；发布期转译为 C11 并经外部 Clang + `lld-link`（Windows-MSVC target）编译链接为零系统导入的原生模块映像（`.ykn`），由宿主在运行时从文件或内存字节直接装载。

## 核心特点

- **致敬经典 Kotlin 体验**：作用域方法、扩展方法/属性、接收器、尾随 Lambda 等特性，必须支持
- **双模同构与混跑**：`.ykb` 字节码与 `.ykn` 原生映像共享同一套对象布局、精确 Shadow Stack GC 与空间接口，同一空间内可双向传递并互调闭包。
- **值与引用双宇宙 + 真泛型**：兼顾堆上 GC 管理的 `class` 与栈/内联平铺的值类型 `struct`、带负载 `enum`；泛型对值类型零装箱特化，对引用类型共享代码。
- **空安全与无异常错误处理**：编译期区分 `T` 与 `T?`；可预期失败用 `T?` 或代数类型 `Result<T, E>`（共用 `?.`、`?:`、`!!` 与后缀 `?` 提前返回），程序缺陷用 `panic` 按空间边界安全回卷。
- **直接原生互操作**：既支持宿主经 `@Native` 注册 C/C++ 函数，也支持在显式开启外部能力的空间内用 `@External` 免胶水直调 Win32 / 外部 C DLL。

```yaniko
fun main() {
    println("Hello, YaniKo!")
}
```

## 仓库结构与当前进度

- `include/yaniko/`：公开 C11 头文件（运行时嵌入接口 `runtime.h`、编译器接口 `compiler.h`、AOT 支撑头 `aot.h`）
- `ykc/`：编译器前端（词法、语法、类型检查与泛型实例化、HIR 内联）、LIR 降级、字节码与 C11 双后端
- `ykrt/core/`：核心运行时（`YkSpace`、精确标记-清除 GC、`.ykn` PE 装载器、`@External` 动态绑定），可不带解释器单独链接
- `ykrt/vm/`：可选的寄存器字节码解释器与 `.ykb` 装载器
- `cli/`：`yani` 命令行工具与 `yani-host` 最小宿主壳
- `tests/`：单元测、纯 AOT 宿主测试、双模混跑宿主测试与 `.yk` 双模一致性用例集

**当前状态**：M1 ~ M4、M4ex（`xmake` 构建系统、Clang/LLD AOT 工具链与 `yaniko.module.yaml` / `yaniko.local.yaml` 清单解耦）、M4ex2（一等定长数组 `Array<T>`、零拷贝切片 `Slice<T>` / `MutableSlice<T>`、零值初始化 `zeroed<T>()`、`Array<UByte>` 二进制底座与互操作属性全拼化）及 M4ex3（`std.ffi` 作用域内存固定 `memScope` 与原生裸指针字符串/字节读写）已完成。

## 构建与测试

仓库使用 `xmake` + `clang-cl` / LLVM 构建：

```powershell
xmake f -m debug -a x64
xmake
xmake test-all
xmake format-check
```

## 文档导航

- 语言规范与码风：[docs/LANG.md](docs/LANG.md)
- 系统架构与模块边界：[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)
- 里程碑与路线图：[docs/proj/ROADMAP.md](docs/proj/ROADMAP.md)
- 文档维护规范：[docs/README.md](docs/README.md)
