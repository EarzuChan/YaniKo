# 001 构建系统与AOT工具链转轨xmake与Clang/LLD

> 本文已将[批次1的“1：双模同构与转译C实现AOT”](../batch1/1：双模同构与转译C实现AOT.md)第 2 点及[批次3的“6：模块装载接口与映像去CRT”](../batch3/6：模块装载接口与映像去CRT.md)第 3 点中对本机 MSVC（`cl.exe` / `link.exe`）与 `libcmt.lib` 的强绑定决定废弃。

日期 2026-12-11。

## 背景

M1~M4 期间，仓库自身通过 `CMake + Ninja + MSVC` 构建，用户侧 `yani build --aot` 则通过 `vswhere.exe` / `vcvarsall.bat` 探测本机 Visual Studio Build Tools，再调用 `cl.exe` + `link.exe` + `libcmt.lib` 产出 `.ykn`。这套链路对开发机和用户机都偏重：必须安装数 GB 的 MSVC 组件，交叉产出 ARM64 `.ykn` 还需额外安装 ARM64 工具集。与此同时，M3 的 [B3-6](../batch3/6：模块装载接口与映像去CRT.md) 已将 `.ykn` 彻底去 CRT 化（`memcpy` / `memset` / `fmod` 全走运行时函数表，零系统导入），唯一残留的 `libcmt.lib` 依赖仅剩 `__chkstk`。借 M4 完成、M5 开启前的空窗期，将开发侧构建系统与用户侧 AOT 工具链一次性切向更轻量的 `xmake + Clang/LLD`。

## 决定

1. **开发侧一次性迁至 `xmake`（不搞双轨）**：
    - 以 `xmake.lua` 取代 `CMakeLists.txt`、`CMakePresets.json` 及 `cmake/` 下的辅助脚本；全量测试通过后直接删除旧 CMake 文件。
    - 默认支持 `clang-cl` / `llvm` 工具链（面向外部 MSVC C++ 宿主静态链接 `ykrt_core` 时以 `clang-cl` 保持 MSVC ABI 兼容），并通过 `compile_commands.json` 衔接 IDE / `clangd`。
    - `ykrt_core` 零 `ykrt_vm` 符号引用检查改用 `llvm-nm` / `llvm-objdump`（不再假定本机存在 `dumpbin.exe`）。
2. **用户侧 AOT 后端切换为外部 Clang + `lld-link`（Windows-MSVC target）**：
    - `yani build --aot` / `yani run --aot` 使用 `clang --target=x86_64-pc-windows-msvc` / `aarch64-pc-windows-msvc` 与 `lld-link /DLL /NOENTRY /NODEFAULTLIB` 产出 `.ykn`，继续完全满足 [B3-6](../batch3/6：模块装载接口与映像去CRT.md) 的 PE 约束（标准 `.pdata` 展开表、零导入表、零 TLS、零 LoadConfig、`EntryPoint == 0`、唯一导出 `yk_get_module_desc`，Debug 模式以 `-gcodeview` + `/DEBUG` 产出 PDB）。
    - `@External`、`@Native` 与双模同构均遵循标准 Windows x64 / ARM64 C ABI，行为与原 MSVC 后端一致，不受影响。
    - 一套 LLVM 工具链即可在 x64 主机上直接交叉产出 ARM64 `.ykn`，无需额外安装 VS ARM64 组件。
3. **`yani.exe` 与 C 工具链解耦，按四级顺序探测**：
    - `yani.exe` 主程序不内置或静态捆绑 Clang/LLD 二进制，保持轻量；开发期跑 `.ykb` 零外部依赖。
    - 执行 AOT 时按固定优先级定位外部 Clang + `lld-link`：① 命令行显式参数（如 `--llvm-dir <dir>`）或环境变量 `YANI_LLVM_DIR`；② 最近祖先目录 `yaniko.local.yaml` 中的 `llvm_dir`（见 [B6-2](./2：模块清单拆为几个yaniko.xxx.yaml.md)）；③ `yani.exe` 同级相邻目录（如 `<yani_dir>/toolchain/`，供未来发行版安装包可选捆绑）；④ 系统 `PATH`（用户独立安装 LLVM）。其中 ①② 显式指定路径但工具缺失时立即报错退出、不静默回退；全部未找到时输出清晰英文错误并退出。
4. **以轻量汇编提供 `__chkstk`，彻底甩掉 `libcmt.lib`**：
    - 非禁用大栈帧探测（严禁 `-mno-stack-arg-probe`），而是为 x64 与 ARM64 各提供一份极简 `chkstk` 汇编实现编入 `ykimage_support`；编译 `image_support.c` 时显式加 `-fno-builtin` 防止 Clang 将 `memcpy` / `memset` 转发优化为自递归。

## 为什么不选别的

- **长期保留 CMake + xmake 双轨**：每次增删源码或调整目标都要同步改两套构建脚本，极易漂移损坏。
- **使用 MinGW / DWARF 路线替代 Windows-MSVC target**：异常展开表格式与 Windows SEH `.pdata` 不一致，会破坏 `pe_loader.c` 的 `RtlAddFunctionTable` 与 `panic` 栈回卷，且静态库与 MSVC 宿主 ABI 不兼容。
- **使用 TinyCC（TCC）作主力 AOT 后端**：Windows x64 `.pdata` 支持弱、不支持 Windows ARM64 且缺乏优化；开发期快编已有 `.ykb` 解释器 + 热替换覆盖，TCC 生态位重叠。
- **将 Clang/LLD 耦合进 `yani.exe` 主程序**：导致核心 CLI 体积暴涨几十 MB；改为独立安装或安装包相邻目录可选捆绑后，同一份 `yani.exe` 既能发精简包也能发完整包。

## 代价

- 切到 Clang 严格告警后，需一次性清理 `ykc` / `ykrt` 及 `c11_emitter` 生成代码中与 MSVC 告警口径不同的部分。
- 需自行维护 x64 与 ARM64 两份极简 `chkstk` 汇编，并补齐大栈帧（`>16KB`）+ `panic` 回卷回归测试。
- 首次做 AOT 构建的用户需安装 LLVM 或下载带 `toolchain/` 的发行包（仅运行 `.ykb` 无需安装）。
