# M6 第八轮复审真实旧产物样本（Y01～Y02 / B8-11）

本目录保存在修复 Y01～Y02 并改动生成端之前，由当前基线工作树（`c314445` 之上第十轮送审版，`.ykb 7.0` / 运行时 ABI 26）真实编译的样本，用于验证升级至 `.ykb 8.0` 与运行时 ABI 27 后在读取版本相关内容或执行初始化前拒绝旧产物。不得用改头或截尾的当前产物代替。

## 输入源码

- `y01_v1.yk` / `y01_v2.yk`：模块 `zz`，`make<A: AnyRef, B: AnyRef>` 内 `val x = ident(a)` 改为 `val x = ident(b)` 且闭包写入 `c.v = y` 改为 `c.v = x`；在 `.ykb 7.0` 中 `x` 的捕获语义类型与存储类型均被写成 `#inst-dep:#inst-dep`。
- `y02_v1.yk` / `y02_v2.yk`：模块 `zz`，`class T<A, B>(val a: A, val b: B, val flag: Boolean)` 内推断字段 `val x = ident(a)` 改为 `val x = ident(b)`，仅实例化 `T<Int, Int>`；在 `.ykb 7.0` 中 `#inst-dep:x` 被直接哈希进 64 位 `mig_layout_hash` 与 `rep_hash`，运行期无法从旧哈希识别缺失证据。

## 产物与来源

| 文件 | 版本 | 生成端 | 说明 |
| --- | --- | --- | --- |
| `y01_v1_v7_0.ykb` | `.ykb 7.0` | `c314445` 上第十轮送审工作树 | `y01_v1.yk` 字节码 |
| `y01_v2_v7_0.ykb` | `.ykb 7.0` | `c314445` 上第十轮送审工作树 | `y01_v2.yk` 字节码 |
| `y01_v1_abi26_x64.ykn` | 运行时 ABI 26 | `c314445` 上第十轮送审工作树 | `y01_v1.yk` x64 原生映像 |
| `y01_v2_abi26_x64.ykn` | 运行时 ABI 26 | `c314445` 上第十轮送审工作树 | `y01_v2.yk` x64 原生映像 |
| `y02_v1_v7_0.ykb` | `.ykb 7.0` | `c314445` 上第十轮送审工作树 | `y02_v1.yk` 字节码 |
| `y02_v2_v7_0.ykb` | `.ykb 7.0` | `c314445` 上第十轮送审工作树 | `y02_v2.yk` 字节码 |
| `y02_v1_abi26_x64.ykn` | 运行时 ABI 26 | `c314445` 上第十轮送审工作树 | `y02_v1.yk` x64 原生映像 |
| `y02_v2_abi26_x64.ykn` | 运行时 ABI 26 | `c314445` 上第十轮送审工作树 | `y02_v2.yk` x64 原生映像 |

SHA-256：

```text
343629E2CB934D982D009068B7950DC04EBFC2914B6AE25A329EFAD68483CECA  y01_v1.yk
6074A2405EE085339554C1FAAACE2B58EF15C33C9162AE7ECC95CDD22077838A  y01_v1_abi26_x64.ykn
BB11CE2E96A887B2DC14442F1F01EEF1A0D832AC852557E538E456A8461945D9  y01_v1_v7_0.ykb
D3ED413BBA1DBDF561D8E8F265B5E71647700E232FDE3B4F076B184C08617B55  y01_v2.yk
FB4A53E05B6DC63ACC8E12062CBC33FBF218A8B27ED0B09531016AA0AA4048DA  y01_v2_abi26_x64.ykn
956328DC7296C13C4B338394EC2FCC3EAABCD25A41AAAB6B76E5D9490ED6A222  y01_v2_v7_0.ykb
5F6EEB8618877B8C310B78356200CCC099A6F52D9E29BFFFD9188372A2611A24  y02_v1.yk
BA26D0E70857A864D4CC9F06EAAA818C94C37ACEC4747B2F3D08801D6602F960  y02_v1_abi26_x64.ykn
2A83D8797187046E439E2283F2BA2C58C78D054B16C4E3D3428FE60E41FE0BAA  y02_v1_v7_0.ykb
18CECDB700BF678AC73ADC42EEA4FB371D554364DA6A8F9AA2F712A015EF0581  y02_v2.yk
88639792E839E0C63B5891CB475B7D1F49D6DD0DEB8F674294D8F15715A1C325  y02_v2_abi26_x64.ykn
EE7D0E36332507C1070F6CD02F4E210A1BB609433801732D9152816A51D86892  y02_v2_v7_0.ykb
```

## 重建步骤

使用 `c314445` 之上第十轮送审工作树构建的 Windows x64 Release `yani.exe`，分别在包含 `yaniko.module.yaml`（`name: zz` / `version: 0.1.0`）与 `src/zz.yk`（对应本目录 `.yk` 文件）的目录上执行：

```powershell
yani.exe build <dir> --bytecode --out out_vm
yani.exe build <dir> --aot --target x64 --out out_aot
```

## 期望

`.ykb 7.0` 与 ABI 26 `.ykn` 可能包含不可信的 `#inst-dep` 捕获键及已哈希进 `mig_layout_hash` / `rep_hash` 的缺失证据，冷装载（文件与字节）与热替换均在读取版本相关内容或执行初始化前拒绝并提示重建。

注意：仓库的 `.gitignore` 忽略 `*.ykb`，提交时须 `git add -f`。
