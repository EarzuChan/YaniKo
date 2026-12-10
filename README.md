# YaniKo

> 草稿：本文件为占位的最简版本，之后会详写。

YaniKo 是一门适用于 Windows（x64 / ARM64）的轻量静态类型语言，写法致敬 Kotlin 风格。YaniKo 代码（俗称 YaniKode，后缀 `.yk`）运行在宿主程序中：开发期解释执行字节码，支持热替换；发布期转译为 C 并用 MSVC 编译成原生模块映像（`.ykn`），由宿主在运行时装载。

当前状态：M3（原生模块映像与 `@External` 直接调用 C/Win32）已完成，下一步为 M4（Kotlin 核心语法糖、真泛型与错误处理）。

- 架构：[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)
- 语言规范：[docs/LANG.md](docs/LANG.md)
- 里程碑：[docs/proj/ROADMAP.md](docs/proj/ROADMAP.md)
