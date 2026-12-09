# YaniKo

> 草稿：本文件为占位的最简版本，之后会详写。

YaniKo 是一门适用于 Windows（x64 / ARM64）的轻量静态类型语言，写法致敬 Kotlin 风格。YaniKo 代码（俗称 YaniKode，后缀 `.yk`）运行在宿主程序中：开发期解释执行字节码，支持热替换；发布期转译为 C 并用 MSVC 编译成机器码，链接进宿主。

当前状态：已完成 M1（最小内核、双模管线与宿主原生函数），准备进入 M2。

- 架构：[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)
- 语言规范：[docs/LANG.md](docs/LANG.md)
- 里程碑：[docs/proj/ROADMAP.md](docs/proj/ROADMAP.md)
