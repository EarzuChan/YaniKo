# M6 第七批续修真实旧产物样本（U01 / B8-11）

本目录保存在修复 U01（跨版本逻辑类型契约）并改动生成端之前，由代码基线 `3ee44d0`（文档提交 `0955ef7` 之上，生成端未变动）真实编译的 `.ykb 3.0` 与 ABI 22 `.ykn` 样本，用于验证升级至 `.ykb 4.0` 与运行时 ABI 23 后在执行前拒绝旧产物。不得用改头或截尾的当前产物代替。

## 输入源码

- `logical_v1.yk`：模块 `zz`，声明 `T.xs: List<String>`，将 `T` 对象交宿主保活后初始化 `panic`。
- `logical_v2.yk`：模块 `zz`，将 `T.xs` 改为 `List<Item>`，读取 `xs[0]` 并检查 `is Item` / `is String`。

两份旧产物中的 `rep_hash` 与迁移元数据均基于擦除后的 `std.List$AnyRef`，无法证明跨版本逻辑类型兼容性。

## 产物与来源

| 文件 | 版本 | 生成端 | 说明 |
| --- | --- | --- | --- |
| `logical_v1_v3_0.ykb` | `.ykb 3.0` | `3ee44d0` | `logical_v1.yk` 字节码 |
| `logical_v2_v3_0.ykb` | `.ykb 3.0` | `3ee44d0` | `logical_v2.yk` 字节码 |
| `logical_v1_abi22_x64.ykn` | 运行时 ABI 22 | `3ee44d0` | `logical_v1.yk` x64 原生映像 |
| `logical_v2_abi22_x64.ykn` | 运行时 ABI 22 | `3ee44d0` | `logical_v2.yk` x64 原生映像 |

SHA-256：

```text
C94E98E5CBF30A125F27D4AD2C22DA6AF5F401823FBA37946180CF8BFE17271A  logical_v1.yk
B5C7971085365F45A2F3F2FE319E4BFA4B002ED5380AA6798237E0DF5E256A16  logical_v2.yk
46A321D95BFF09C570EC8349F4DD0953624F2990348F7E7D69B55AAD85C35A5A  logical_v1_v3_0.ykb
C20F69E0AC7FA6A4250C4BCC56CA01EC5B29CDD329A04D40771FBFE04861D80F  logical_v2_v3_0.ykb
087527639B4B195CE8E5F69C476348F9256EEC1CC6508AD2A5DD3C7E1AB9A3B9  logical_v1_abi22_x64.ykn
A6E57E1571938947CACA7927F07AE0840D23DE785FA2A952DF0928E633647948  logical_v2_abi22_x64.ykn
```

## 重建步骤

检出 `3ee44d0`，以 Windows x64 Release 构建 `yani.exe` 后，分别在包含 `yaniko.module.yaml`（`name: zz` / `version: 0.1.0`）与 `src/zz.yk`（分别为 `logical_v1.yk` / `logical_v2.yk`）的目录上执行：

```powershell
yani.exe build <v1_dir> --bytecode --out out_v1_vm
yani.exe build <v1_dir> --aot --target x64 --out out_v1_aot
yani.exe build <v2_dir> --bytecode --out out_v2_vm
yani.exe build <v2_dir> --aot --target x64 --out out_v2_aot
```

## 期望

`.ykb 3.0` 与 ABI 22 `.ykn` 缺少逻辑类型表示与迁移契约证据，冷装载（文件与字节）与热替换均在读取版本相关内容或执行初始化前拒绝并提示重建。

注意：仓库的 `.gitignore` 忽略 `*.ykb`，提交时须 `git add -f`。
