# M6 第七轮复审真实旧产物样本（X01～X03 / B8-11）

本目录保存在修复 X01～X03 并改动生成端之前，由当前基线工作树（`c314445` 之上第九轮送审版，`.ykb 6.0` / 运行时 ABI 25）真实编译的样本，用于验证升级至 `.ykb 7.0` 与运行时 ABI 26 后在读取版本相关内容或执行初始化前拒绝旧产物。不得用改头或截尾的当前产物代替。

## 输入源码

- `x01_v1.yk` / `x01_v2.yk`：模块 `zz`，四重载签名、函数体与声明顺序均不变，`T<A : AnyRef>(val a: A)` 的推断字段从 `val x = pick(a)` 改为 `val x = other(a)`，经 `Carrier(T<String>("x"))` 保活并在初始化 `panic` 与强制 GC 后重装。
- `x03_v1.yk` / `x03_v2.yk`：模块 `zz`，全特化泛型 `class T<A, B>(val a: A, val b: B)` 的字段从 `val x: A = a` 改为 `val x: B = b`，仅实例化 `T<Int, Int>`。

这组旧产物同时缺少：

1. X01：`DeclKeyTrialCtx` 跟踪开关在 `registerTypeMembers` 首次推断后才开启，导致 `T<*>` 漏标 `#inst-dep:x` 且缺失 `rep-inst:zz.T<String>`；
2. X02：`.ykb 6.0` 捕获身份键依赖词法出现序号（`ifIdx`、`whenIdx`、`armIdx` 等）且缺少 `AMBIG_CAPTURE` 语义标记；
3. X03：全特化泛型跳过声明形参来源保留，丢失 `#param:<i>` 与 `#tp:O<i>` / `#tp:F<i>`。

## 产物与来源

| 文件 | 版本 | 生成端 | 说明 |
| --- | --- | --- | --- |
| `x01_v1_v6_0.ykb` | `.ykb 6.0` | `c314445` 上第九轮送审工作树 | `x01_v1.yk` 字节码 |
| `x01_v2_v6_0.ykb` | `.ykb 6.0` | `c314445` 上第九轮送审工作树 | `x01_v2.yk` 字节码 |
| `x01_v1_abi25_x64.ykn` | 运行时 ABI 25 | `c314445` 上第九轮送审工作树 | `x01_v1.yk` x64 原生映像 |
| `x01_v2_abi25_x64.ykn` | 运行时 ABI 25 | `c314445` 上第九轮送审工作树 | `x01_v2.yk` x64 原生映像 |
| `x03_v1_v6_0.ykb` | `.ykb 6.0` | `c314445` 上第九轮送审工作树 | `x03_v1.yk` 字节码 |
| `x03_v2_v6_0.ykb` | `.ykb 6.0` | `c314445` 上第九轮送审工作树 | `x03_v2.yk` 字节码 |
| `x03_v1_abi25_x64.ykn` | 运行时 ABI 25 | `c314445` 上第九轮送审工作树 | `x03_v1.yk` x64 原生映像 |
| `x03_v2_abi25_x64.ykn` | 运行时 ABI 25 | `c314445` 上第九轮送审工作树 | `x03_v2.yk` x64 原生映像 |

SHA-256：

```text
B9C9FC26728EB0D82B3BCB144226731D4B8BBE32FF0635CF7A95F6D774F4F2A0  x01_v1.yk
DAC08B38E4B8641D4A57D50A381187ED0D6D3A9C04D8E55867E1EEBDF8C2D068  x01_v1_abi25_x64.ykn
8FB0626467B7BD1C1915D96BABBD08E4463A77B567EFEC1F3D8F090BB888224F  x01_v1_v6_0.ykb
2BDA4A3C813DBBE3DDD14CF7CD53A0155455A47CC33EDD393C66C6CED575DEB5  x01_v2.yk
D9061D2638140CC448D601D3B46A9FF5A3CCE998D0390F68EBCD18D8ABCF41C6  x01_v2_abi25_x64.ykn
A812CC839341178DF2C51FBE3056F61B775293919738B04E719FE76347EBB6C0  x01_v2_v6_0.ykb
C78BE53DFCDA2568C0DFC0D9792E47C7B412075E74A224A3A568EDABE877CB38  x03_v1.yk
708012E102C96D072A346BFFBD79D98B3D90350631550128A1175CAA275CA693  x03_v1_abi25_x64.ykn
19FA8AF74EE69F7DA1820DECC6AD97E41C2B30C00D1C2BF6AEF0AD5B2E93D467  x03_v1_v6_0.ykb
AE1310D4F539A4DE9634EB4680A3458B456A9582216EA59B2DEACAC45C0555AD  x03_v2.yk
DE62C522B48BFD88143CF275BA554E808FB49733A0289B785B65892985EA3581  x03_v2_abi25_x64.ykn
D700160E15CA51B4C069B55A0BE4025A24084B2DA0483B44BDFC8F8AA6F023D3  x03_v2_v6_0.ykb
```

## 重建步骤

使用 `c314445` 之上第九轮送审工作树构建的 Windows x64 Release `yani.exe`，分别在包含 `yaniko.module.yaml`（`name: zz` / `version: 0.1.0`）与 `src/zz.yk`（对应本目录 `.yk` 文件）的目录上执行：

```powershell
yani.exe build <dir> --bytecode --out out_vm
yani.exe build <dir> --aot --target x64 --out out_aot
```

## 期望

`.ykb 6.0` 与 ABI 25 `.ykn` 缺少 X01～X03 修复后的确定性契约证据，冷装载（文件与字节）与热替换均在读取版本相关内容或执行初始化前拒绝并提示重建。

注意：仓库的 `.gitignore` 忽略 `*.ykb`，提交时须 `git add -f`。
