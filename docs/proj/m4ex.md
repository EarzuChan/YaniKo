# M4ex 任务清单：构建系统、AOT 工具链轻量化与清单解耦（xmake + Clang/LLD + 多 YAML）

承接 [ROADMAP.md](ROADMAP.md) 的 M4ex、[架构地图](../ARCHITECTURE.md)、[M4 任务清单](m4.md) 及相关 ADR（重点：[B3-6](../adr/batch3/6：模块装载接口与映像去CRT.md)、[B4-2](../adr/batch4/2：@External直接互操作与原生回调后置.md)、[B5-1](../adr/batch5/1：yani.yaml模块清单与依赖隔离边界.md)、[B6-1](../adr/batch6/1：构建系统与AOT工具链转轨xmake与Clang-LLD.md)、[B6-2](../adr/batch6/2：模块清单拆为几个yaniko.xxx.yaml.md)）。`batch5` 随 M4 关闭封存，本期新立的工具链转轨与清单拆分决策已写入 `docs/adr/batch6/`（与后续 M5 共用批次，不单独封存）。

> **本期原则**：
> - **一次性转轨，不搞双轨**：完成迁移并跑绿全量回归后直接删除 `CMakeLists.txt`、`CMakePresets.json` 与 `cmake/`，避免长期维护两套构建脚本。
> - **现有能力零退化**：`.ykn` 双路径装载（文件 + 字节）、`panic` 栈回卷、`@External` / `@Native`、双模混跑、`std` 独立模块、跨模块按空间导入表与 `YK_GC_STRESS=1` 全部保持一致。
> - **`yani` 与 C 工具链解耦**：`yani.exe` 本身不内置/捆绑编译器二进制，保持轻量；开发期跑 `.ykb` 零外部依赖，仅在 `--aot` 时探测外部 Clang + `lld-link`（支持安装包相邻目录可选捆绑或用户独立安装）。
> - **死守 `.ykn` 硬约束**：Clang/LLD 产出的 `.ykn` 必须满足 [B3-6](../adr/batch3/6：模块装载接口与映像去CRT.md) 全部 PE 校验（Windows-MSVC target、标准 `.pdata` 展开表、零导入表、零 TLS、零 LoadConfig、`EntryPoint == 0`、唯一导出 `yk_get_module_desc`）。
> - **不越界**：不改动语言语法与语义；不提前介入 M5 插件系统（`plugin.h`）或 M6 `.yklib`。

---

## 开工裁决

1. **开发侧构建系统切换为 `xmake`**：以 `xmake.lua` 取代 `CMakeLists.txt`、`CMakePresets.json` 及 `cmake/` 下的辅助脚本；默认面向 `clang-cl` / `llvm`（兼顾与 MSVC C++ 宿主静态链接时的 MSVC ABI 兼容），并支持自动导出 `compile_commands.json` 供 IDE / `clangd` 使用。
2. **用户侧 AOT 工具链切换为外部 Clang + `lld-link`**：`yani build --aot` 与 `yani run --aot` 改为调用 `--target=x86_64-pc-windows-msvc` / `aarch64-pc-windows-msvc` 的 `clang` 与 `lld-link`，不再强依赖本机 Visual Studio Build Tools 与 `libcmt.lib`。
3. **工具链四级发现规则**：`yani` 在执行 AOT 编译时按固定优先级定位 Clang + `lld-link`：
   - 命令行显式参数（`--llvm-dir <dir>`）或环境变量 `YANI_LLVM_DIR`；
   - 从目标模块目录（单文件模式为该 `.yk` 文件所在目录）向上逐级父目录找到的最近一份 `yaniko.local.yaml` 中的 `llvm_dir`；
   - `yani.exe` 同级相邻目录（如 `<yani_dir>/toolchain/`，供未来发行版安装包可选捆绑，不耦合进主程序）；
   - 系统 `PATH`（用户独立安装 LLVM 的场景）。
   显式配置（前两级）指向的目录缺失 `clang.exe` 或 `lld-link.exe` 时直接报错退出、不静默回退；全部未找到时输出清晰的英文错误提示并退出，遵循 CLI 非交互原则。
4. **零 `libcmt.lib` 的 `__chkstk` 供给**：不禁用栈探测（严禁使用 `-mno-stack-arg-probe`），而是引入轻量 `chkstk` 汇编实现（x64 / ARM64 各一份，源自 LLVM `compiler-rt` 风格）直接编入 `ykimage_support.obj`，彻底解除 `.ykn` 对 `libcmt.lib` 的最后一项依赖。
5. **模块清单更名 `yaniko.module.yaml` 与 `yaniko.local.yaml` 本机解耦**：
   - 将原 `yani.yaml` 一次性更名为 `yaniko.module.yaml`（不留兼容别名，含 `std/yaniko.module.yaml`），承载进 Git 的模块语义与契约配置。
   - 新增不进 Git（列入根 `.gitignore`）、仅由 `cli` 读取的 `yaniko.local.yaml`（`ykc` 内核与 `compiler.h` 完全不感知），复用严格 YAML 1.2 子集解析器，首期仅支持可选键 `llvm_dir`（相对路径按该 `yaniko.local.yaml` 所在目录解析，未知键直接报错）。

---

## 已定口径

- **`.ykn` 映像的 Clang/LLD 编译与链接参数**：
  - 编译 `image_support.c`：`clang --target=<x86_64|aarch64>-pc-windows-msvc -std=c11 -O2 -fno-builtin -fno-stack-protector`（禁用 `memcpy`/`memset` 内建替换，防自递归爆栈；不传 x86 专属的 `-mno-red-zone` 以免 ARM64 `-Werror` 报未使用参数），配合对应架构的 `chkstk` 目标文件打包/产出 `ykimage_support_<arch>.obj`（或 `.lib`）。
  - 编译生成 C11：`clang --target=<x86_64|aarch64>-pc-windows-msvc -std=c11 -ffreestanding -DYK_AOT_IMAGE -fno-stack-protector`（Debug 加 `-O0 -gcodeview`，Release 加 `-O2`）；同步移除 `c11_emitter.cpp` 生成代码与 `tests/c_aot_image_header_check.c` 中对 UCRT `<math.h>` / `<string.h>` 的包含（在 `include/yaniko/aot.h` 的 `YK_AOT_IMAGE` 分支直接声明 `memcpy` / `memset` 原型，仅保留 `<float.h>` / `<limits.h>` / `<stddef.h>` / `<stdint.h>` 四个 Clang 内置 freestanding 头与 `aot.h`），确保零 Windows SDK 环境下可直接编译。
  - 链接 `.ykn`：`lld-link /nologo /DLL /NOENTRY /NODEFAULTLIB /INCREMENTAL:NO /MACHINE:<X64|ARM64>`（Debug 加 `/DEBUG /PDB:<path>`），输入为模块 `.obj` 与 `ykimage_support_<arch>.obj`，零系统导入。
  - 核查 Clang+LLD 产出的重定位类型与节属性是否完全通过 [pe_loader.c](../../ykrt/core/pe_loader.c) 校验；若发现合法但此前未遇到的只读/对齐节细节，须先确认安全性再处理。
- **`yaniko.module.yaml` 与 `yaniko.local.yaml` 解析与查找口径**：
  - `ykc/common/manifest.*` 中模块清单文件名统一切为 `yaniko.module.yaml`；`std/yani.yaml` 迁为 `std/yaniko.module.yaml`，全量测试与 CLI 提示同步更新。
  - `cli` 新增 `yaniko.local.yaml` 向上父目录查找与解析（复用严格 YAML 1.2 子集词法/语法检查，仅接受可选字符串键 `llvm_dir`，未知键或非法类型直接报英文错误）；根 `.gitignore` 加入 `yaniko.local.yaml`。
- **`xmake.lua` 目标与构建期检查**：
  - 平移全部目标：`ykrt_core`、`ykrt_vm`、`ykimage_support`、`ykc`、`yani`、`yani_host`、`c_header_check`、`c_aot_image_header_check`、`yk_ext_test`、`yk_ext_iso_a`、`yk_ext_iso_b`、`yk_std_modules`、`yk_tests`、`pure_aot_test`、`host_tests`。
  - 构建期脚本平移至 `xmake.lua` 规则/钩子：
    - `std/src/*.yk` 内嵌头生成（原 `cmake/GenStdEmbed.cmake`）；
    - `ykrt_core` 零 `ykrt_vm` 符号引用检查（原 `cmake/CheckCoreNoVm.cmake`，改用 `llvm-nm` / `llvm-objdump`，可选兼容 `dumpbin`）；
    - `clang-format` 格式检查自定义任务（原 `cmake/CheckFormat.cmake`）；
    - 测试任务（`xmake test` 或自定义任务）一键跑常规模式与 `YK_GC_STRESS=1` 压力模式。

---

## 一期：清单拆分、AOT 工具链抽象与 Clang/LLD 后端打通

- [x] **运行时与代码生成 Clang / Freestanding 兼容**：
  - [include/yaniko/aot.h](../../include/yaniko/aot.h) 与 [ykrt/core/image_support.c](../../ykrt/core/image_support.c) 补齐 Clang 宏分支（`__attribute__((noinline))`、`YK_AOT_IMAGE` 下 `memcpy`/`memset` 原型声明与 `-fno-builtin` 兼容），移除生成 C11 与 `c_aot_image_header_check.c` 对 `<math.h>` / `<string.h>` 的依赖。
  - 新增 x64 与 ARM64 轻量 `chkstk` 汇编实现，编入 `ykimage_support`，彻底移除 `.ykn` 链接对 `libcmt.lib` 的依赖。
  - 清理 `ykc`、`ykrt` 及 `c11_emitter` 生成代码在 Clang 严格告警（`-Wall -Wextra -Werror`）下的告警差异。
- [x] **`yaniko.module.yaml` 更名、`yaniko.local.yaml` 与 CLI AOT 工具链切换**：
  - 将模块清单文件名统一更名为 `yaniko.module.yaml`（更新 `manifest.*`、`std/yaniko.module.yaml`、`cli` 与多模块单测）；在根 `.gitignore` 中忽略 `yaniko.local.yaml`。
  - 在 `cli` 实现 `yaniko.local.yaml` 向上逐级查找与严格校验（仅认 `llvm_dir`，拒绝未知键）。
  - 以 Clang + `lld-link` 工具链实现取代 `cli/msvc_toolchain.*`，打通四级探测（`--llvm-dir` / `YANI_LLVM_DIR` -> 最近祖先 `yaniko.local.yaml` 的 `llvm_dir` -> 相邻 `toolchain/` -> `PATH`）与显式路径缺失时的 Fail-Fast 报错，补齐单测覆盖。
  - 确认 x64 与 ARM64 目标的编译、链接、Debug PDB 生成以及无工具链时的报错提示均符合非交互规范。
- [x] **大栈帧与 PE 装载回归补齐**：
  - 新增双模一致性用例：函数内声明超过 16KB 的局部值类型/数组（触发 `__chkstk`），并验证跨该栈帧触发 `panic` 能正常回卷与打印调用栈。
  - 验证文件装载、字节装载、ACG 拒绝字节装载与 ARM64 交叉产出 `.ykn` 全部通过。

## 二期：仓库构建迁至 `xmake` 与清理 CMake

- [x] **编写 `xmake.lua` 并对齐全部构建目标**：
  - 覆盖 `ykrt_core`、`ykrt_vm`、`ykimage_support`、`ykc`、`yani`、`yani_host`、头文件 C11 检查、三个 `@External` 测试 DLL、`std.ykb` / `std_<arch>.ykn` 及三套测试程序。
  - 平移 `GenStdEmbed`、`CheckCoreNoVm`（支持 `llvm-nm`）、`format-check` 与测试入口，配置自动导出 `compile_commands.json`。
- [x] **删旧切新与文档同步**：
  - 全量验证通过后删除 `CMakeLists.txt`、`CMakePresets.json` 与 `cmake/` 目录。
  - 更新 [docs/LANG.md](../LANG.md) 与 [docs/ARCHITECTURE.md](../ARCHITECTURE.md) 中的 `yaniko.module.yaml` / `yaniko.local.yaml` 及构建基线说明、[README.md](../../README.md) 的构建描述，以及 [AGENTS.md](../../AGENTS.md) 若有相关提及处（[B6-1](../adr/batch6/1：构建系统与AOT工具链转轨xmake与Clang-LLD.md)、[B6-2](../adr/batch6/2：模块清单拆为几个yaniko.xxx.yaml.md) 已随开期落盘）。

---

## 退出验收

- [x] 全仓仅以 `xmake` 构建，旧 `CMakeLists.txt` / `CMakePresets.json` / `cmake/` 已彻底清理。
- [x] 模块清单统一迁至 `yaniko.module.yaml`；多模块仓库根目录或模块目录的 `yaniko.local.yaml`（`llvm_dir`）、四级工具链优先级、未知键拦截与显式路径缺失 Fail-Fast 均通过自动化测试验证。
- [x] 在 `xmake` + Clang/LLD 环境下，全套测试在常规模式与 `YK_GC_STRESS=1` 下全绿：`yk_tests`（含双模一致性与新增 `>16KB` 大栈帧 `__chkstk` / `panic` 用例）、`pure_aot_test`、`host_tests`（含 `@External`、`@Align`、ACG、AOT↔VM 混跑与多模块契约校验）。
- [x] `yani build --aot` 在不依赖 VS Build Tools、Windows SDK 与 `libcmt.lib` 的纯 Clang/LLD 环境下可正常产出 `.ykn`；x64 主机无需 ARM64 VS 组件即可交叉产出 ARM64 `.ykn`。
- [x] `ykrt_core` 构建期零 `ykrt_vm` 符号检查在 LLVM 工具链下有效运行。
- [x] [LANG.md](../LANG.md)、[ARCHITECTURE.md](../ARCHITECTURE.md) 与 [README.md](../../README.md) 已同步更新（与 [B6-1](../adr/batch6/1：构建系统与AOT工具链转轨xmake与Clang-LLD.md)、[B6-2](../adr/batch6/2：模块清单拆为几个yaniko.xxx.yaml.md) 一致）。

---

## 施工笔记

- **单文件 `image_support.c` 内嵌 `__chkstk` 顶层汇编**：在 [ykrt/core/image_support.c](../../ykrt/core/image_support.c) 中通过 `__extension__ __asm__(...)` 直接内嵌 x64 与 ARM64 两份 Windows MSVC ABI `__chkstk` 汇编，保持单文件产出单个 `ykimage_support_<arch>.obj`，避免 `.lib` 归档在零符号引用模块下漏拉 `yk_get_module_desc` 导出，同时消除对 `llvm-lib.exe` 的依赖。
- **Clang C11 必须显式传 `-funwind-tables` 与 `-nostdlibinc`**：`clang --target=<arch>-pc-windows-msvc -std=c11` 默认不为 C 函数生成 `.pdata`/`.xdata` 展开表，会导致 `panic` 经 `longjmp` 回卷跨 `.ykn` 栈帧时触发 `STATUS_BAD_FUNCTION_TABLE`；补齐 `-funwind-tables` 后文件装载、字节装载、大栈帧与 AOT↔VM 混跑回卷均正常。同时配合 `-ffreestanding -nostdlibinc` 彻底屏蔽宿主系统/UCRT 头目录并省去 Clang 对 VS 注册表的探测开销，在装有 VS 的开发机上也能硬性保证零 Windows SDK 依赖。
- **开发侧全链路 LLVM 化与 `llvm_dir` 兼容**：`xmake.lua` 默认启用 `set_toolchains("clang-cl", { llvm = true })`，使编译（`clang-cl`）、静态归档（`llvm-ar`）与链接（`lld-link`）全链路走 LLVM（不再回落到 MSVC `link.exe`）；`--llvm-dir` / `YANI_LLVM_DIR` / `yaniko.local.yaml` 的 `llvm_dir` 同时兼容传 LLVM 根目录或直接含 `clang.exe` 与 `lld-link.exe` 的 `bin` 目录，缺失工具依旧严格 Fail-Fast。
- **Clang 严格前端校验暴露的历史隐患**：
  - `c11_emitter.cpp` 的 `#line` 指令路径原用八进制转义非 ASCII 字节，Clang 严格拒绝 unevaluated string literal 中的八进制转义；改为 `escapeLineDirectivePath` 保留 UTF-8 原始字节（仅转义 `\` 与 `"`），中文路径 AOT 回归通过。
  - `mangler.cpp` 补齐 `TypeKind::RawArray` 分支，`typechecker_generics.cpp` 清理未使用的内部函数。
  - `clang-cl` Debug 模式下暴露出 `typechecker.cpp` 中 `registerTypeMembers` 与 `resolveDelegatedMemberProperties` 等遍历 `m_typeOrder` 期间因泛型实例化追加导致 vector 迭代器失效的问题，统一改为按索引遍历修复。
- **验证结果**：`xmake`（`clang-cl` 工具链 + Clang/LLD 23.1.7 AOT 后端）下 Debug 与 Release 模式的 `yk_tests`（54/54 单测 + 48/48 双模用例 + ARM64 交叉 `.ykn` PE 校验）、`pure_aot_test`、`host_tests` 在常规模式与 `YK_GC_STRESS=1` 下全部通过，`xmake format-check`（68 files）通过。
