本项目是巨大的 MonoRepo，一句话描述：（目前暂只）适用于 WINDOWS 的轻量方便的编程语言，语法受到 Kotlin 启发，但设计上更因地制宜。

开工前看 docs/。

README.md 是项目自述。

docs/README.md 是文档治理说明。

docs/LANG.md 是语言规范：写 YaniKo 代码、改编译器前先看；未列出的语法一律不支持。

未经主人许可，不得妄动本项目的东西。

## 仓库码风

通用（由 `.editorconfig` 约束）：UTF-8 无 BOM、LF 换行（仅 `.bat` / `.cmd` 用 CRLF）、4 空格缩进、行宽 240。

YaniKo（`.yk`）码风见 docs/LANG.md 的“码风”一节。

C/C++（`ykc` / `ykrt` / `cli`；M1 起由 `.clang-format` / `.clang-tidy` 自动检查）：

- 花括号不换行（K&R），与 YaniKo 一致。
- 对外 C 接口：函数 `yk_snake_case`，类型 `YkPascalCase`，宏与常量 `YK_UPPER_CASE`。
- C++ 内部：命名空间 `yk`，类型 `PascalCase`，函数与变量 `camelCase`，成员变量 `m_` 前缀。
- ykrt 内部 C（非对外接口）：core 的非 `static` 函数用 `ykrt_` 前缀，vm 用 `ykvm_` 前缀；类型仍用 `YkPascalCase`；结构体成员 `snake_case`、不加 `m_`；宏用 `YK_` / `YKRT_` / `YKVM_` 前缀；`static` 函数用 `snake_case` 不加前缀。
- AOT 生成的符号为 `yk_` 后紧跟数字（长度前缀），对外 API 为 `yk_` 后跟字母，两者不会冲突；手写代码不得定义 `yk_` 后跟数字的符号。
- C++ 异常不得穿越 `include/yaniko/` 的 C 接口。
- MSVC 统一加 `/utf-8`。
- 注释用中文（**注释行末勿带句号**），标识符用英文（`std/` 中的 `.yk` 代码同样适用）。
- 面向用户的字符串（编译诊断、运行时错误与 `panic` 信息、CLI 提示与帮助、日志）一律用英文（`std/` 中的 `.yk` 代码同样适用）。

## 规范未写明时

实现中遇到 docs/LANG.md 未写明的语义细节时，不要自行决定：先列出若干选项及利弊请主人裁决，裁决后把结论补进 LANG.md。无法询问主人时，以 Kotlin 语言规范为准，并在交付时说明。
