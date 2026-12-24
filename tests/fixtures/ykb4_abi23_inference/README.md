# M6 最终整改真实旧产物样本（V01 / 热更新 B / B8-11）

本目录保存在修复 V01、落实热更新 B（B8-14）并改动生成端之前，由基线 `8386214`（实现与检查点 `0399ea6` 相同）真实编译的 `.ykb 4.0` 与 ABI 23 `.ykn` 样本，用于验证升级至 `.ykb 5.0` 与运行时 ABI 24 后在执行前拒绝旧产物。不得用改头或截尾的当前产物代替。

## 输入源码

- `inferred_v1.yk` / `inferred_v2.yk`：模块 `hot`，共享泛型 `T<A, B>` 的推断字段从 `val x = a` 改为 `val x = b`。
- `split_v1.yk` / `split_v2.yk`：模块 `zz`，因重载分派拆出的 `Split<String>` 含推断字段 `val z = 2`，将 `xs: List<String>` 改为 `List<Item>`。

这组旧产物同时存在两类证据缺失：
1. V01：共享泛型推断字段丢失声明参数来源、含推断字段的拆分实例跳过表示登记、深层类型别名链可能被截断占位掩盖；
2. 热更新 B：`.ykb 4.0` 使用出现序号配对匿名声明、缺少捕获来源/方式及外层函数体歧义证据，且 `mig_call_sig_hash` 未包含 `witnessSlots` 逻辑绑定。

## 产物与来源

| 文件 | 版本 | 生成端 | 说明 |
| --- | --- | --- | --- |
| `inferred_v1_v4_0.ykb` | `.ykb 4.0` | `8386214` | `inferred_v1.yk` 字节码 |
| `inferred_v2_v4_0.ykb` | `.ykb 4.0` | `8386214` | `inferred_v2.yk` 字节码 |
| `inferred_v1_abi23_x64.ykn` | 运行时 ABI 23 | `8386214` | `inferred_v1.yk` x64 原生映像 |
| `inferred_v2_abi23_x64.ykn` | 运行时 ABI 23 | `8386214` | `inferred_v2.yk` x64 原生映像 |
| `split_v1_v4_0.ykb` | `.ykb 4.0` | `8386214` | `split_v1.yk` 字节码 |
| `split_v2_v4_0.ykb` | `.ykb 4.0` | `8386214` | `split_v2.yk` 字节码 |
| `split_v1_abi23_x64.ykn` | 运行时 ABI 23 | `8386214` | `split_v1.yk` x64 原生映像 |
| `split_v2_abi23_x64.ykn` | 运行时 ABI 23 | `8386214` | `split_v2.yk` x64 原生映像 |

SHA-256：

```text
22DC529969946615F9DCD2E4A8EE5A48D894376902CBC096A523A074478E23C9  inferred_v1.yk
FA65433CD63B7C7B69AF174CCC13CC72F035E694A9BB972EE9EE69E13BD541A6  inferred_v1_abi23_x64.ykn
43927A57ADAB54EA0EE270902A1379E969884F09D7C83899F909CE3F55547668  inferred_v1_v4_0.ykb
B3D569DF30D348F00C1EA0B55EA76BEE1BA102757D91288F7DF9FD92D50403B8  inferred_v2.yk
246485ED3FCE2DFC705A1383BB1E9B7F8F6999916C4ED5C1A993B6725F6808BB  inferred_v2_abi23_x64.ykn
ABFA59CC660DD07F5F37D66013C61BEC46C2212E5F495E6C87AA8571E58B470E  inferred_v2_v4_0.ykb
891939C688753107CA11E28DF9F799568AB098F9BBF629F5ECA25D574F3C8D6D  split_v1.yk
6434D83BE976EDC4EB2A2E7302996202B887219816FBE127D4C9995026F38118  split_v1_abi23_x64.ykn
468381A751F057216D5162D355745208F3A57E531868C9EC2ADFC583916B03C9  split_v1_v4_0.ykb
C7212493342163D691910766167F4DB95DCF35B84AF2F6CB7A400D651D2E1C12  split_v2.yk
3378ABA7FEC1099837F75043107721B3C8AC1440DB27703C08C368D2DBBB038E  split_v2_abi23_x64.ykn
F805DCDF873FEB70B7104F3041FBCCD2F630B8E8FAF8B37183590A82344D3CB7  split_v2_v4_0.ykb
```

## 重建步骤

检出 `8386214`（或 `0399ea6`），以 Windows x64 Release 构建 `yani.exe` 后，分别在包含 `yaniko.module.yaml`（`name: hot` 或 `name: zz` / `version: 0.1.0`）与 `src/<name>.yk`（对应本目录 `.yk` 文件）的目录上执行：

```powershell
yani.exe build <dir> --bytecode --out out_vm
yani.exe build <dir> --aot --target x64 --out out_aot
```

## 期望

`.ykb 4.0` 与 ABI 23 `.ykn` 缺少完整的 V01 声明证据与热更新 B 兼容性证据，冷装载（文件与字节）与热替换均在读取版本相关内容或执行初始化前拒绝并提示重建。

注意：仓库的 `.gitignore` 忽略 `*.ykb`，提交时须 `git add -f`。
