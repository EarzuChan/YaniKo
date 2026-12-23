# M6 第六轮复审真实旧产物样本（W01～W04 / B8-11）

本目录保存在修复 W01～W04 并改动生成端之前，由基线 `c314445` 真实编译的 `.ykb 5.0` 与 ABI 24 `.ykn` 样本，用于验证升级至 `.ykb 6.0` 与运行时 ABI 25 后在读取版本相关内容或执行初始化前拒绝旧产物。不得用改头或截尾的当前产物代替。

## 输入源码

- `w01_v1.yk` / `w01_v2.yk`：模块 `zz`，全特化泛型 `Split<Int>` 的固定引用泛型字段 `xs: List<String>` 改为 `List<Item>`，经 `Carrier` 保活并在初始化 `panic` 与强制 GC 后重装。
- `w02_v1.yk` / `w02_v2.yk`：模块 `zz`，共享泛型函数 `make<A: AnyRef, B: AnyRef>` 将推断局部 `val x = a` 改为 `val x = b` 并改写闭包内 `c.v = x`。

这组旧产物同时缺少：
1. W01 / W04：`rep_hash` 对全特化泛型误用 `maskInnerErased = true` 抹除声明内固定引用实参，且拆分实例依赖首次实例化顺序与缓存；
2. W02：`mig_call_sig_hash` / `mig_vslot_sig_hash` 与闭包捕获身份基于已擦除的 `AnyRef`，丢失共享泛型声明的参数位置来源；
3. W03：局部捕获身份缺少词法作用域路径，绑定方法引用缺少接收者来源身份并用独立 `frefAlpha` 归一化。

## 产物与来源

| 文件 | 版本 | 生成端 | 说明 |
| --- | --- | --- | --- |
| `w01_v1_v5_0.ykb` | `.ykb 5.0` | `c314445` | `w01_v1.yk` 字节码 |
| `w01_v2_v5_0.ykb` | `.ykb 5.0` | `c314445` | `w01_v2.yk` 字节码 |
| `w01_v1_abi24_x64.ykn` | 运行时 ABI 24 | `c314445` | `w01_v1.yk` x64 原生映像 |
| `w01_v2_abi24_x64.ykn` | 运行时 ABI 24 | `c314445` | `w01_v2.yk` x64 原生映像 |
| `w02_v1_v5_0.ykb` | `.ykb 5.0` | `c314445` | `w02_v1.yk` 字节码 |
| `w02_v2_v5_0.ykb` | `.ykb 5.0` | `c314445` | `w02_v2.yk` 字节码 |
| `w02_v1_abi24_x64.ykn` | 运行时 ABI 24 | `c314445` | `w02_v1.yk` x64 原生映像 |
| `w02_v2_abi24_x64.ykn` | 运行时 ABI 24 | `c314445` | `w02_v2.yk` x64 原生映像 |

SHA-256：

```text
0B97B142A25F84F6AD0C16632543D00C0B3FF03934FC3480746FAB4539C4EFB4  w01_v1.yk
02CEA78A5066B206ECC8BEBE4581CDBCA2EEB2FEC5A90D4F367E1851AE7FF33D  w01_v1_abi24_x64.ykn
90305B7A464FC2477DCB14EF345D198AA465495D87E4CEC21EF48589CA3AF1A3  w01_v1_v5_0.ykb
2162B4DC44F709749405A1F31119A48BDA941BEA7A657010073BA995F052052B  w01_v2.yk
BD81D26B6F73C6149ADA7610B5210A3B44F7299D2E5EB877EF1B9399E5CA96AB  w01_v2_abi24_x64.ykn
AD7DFE7CA8DF448EAB54D49F51FE2A6BBF9FF3973EF0EBDC0456632BB0EF3A97  w01_v2_v5_0.ykb
800B52144B88A18305E1ECCD7746E93E01DACFD2B124D0C68B5D3EDBEBF97F0E  w02_v1.yk
48B19F69D1B56BBE8361C5F42F768FF72236BBD29CEC8EBE80C3FFB702BCE407  w02_v1_abi24_x64.ykn
F9448BBCADF9592904847184B11851252B1F13C9ACD4024CDF2C925A686F9717  w02_v1_v5_0.ykb
726229B88B16B985A523911412A55C1B169C493DAD81C78CF92FD537A40D7F8E  w02_v2.yk
398BAB4B7ABB833C61369F6FB1183995BA6B00DE57BFA62707188E4E030987DA  w02_v2_abi24_x64.ykn
495174F1FF1FED8C291F86359136330F4A24214FBFC41A6339AEBB45CF926FA8  w02_v2_v5_0.ykb
```

## 重建步骤

检出 `c314445`，以 Windows x64 Release 构建 `yani.exe` 后，分别在包含 `yaniko.module.yaml`（`name: zz` / `version: 0.1.0`）与 `src/zz.yk`（对应本目录 `.yk` 文件）的目录上执行：

```powershell
yani.exe build <dir> --bytecode --out out_vm
yani.exe build <dir> --aot --target x64 --out out_aot
```

## 期望

`.ykb 5.0` 与 ABI 24 `.ykn` 缺少 W01～W04 修复后的确定性契约证据，冷装载（文件与字节）与热替换均在读取版本相关内容或执行初始化前拒绝并提示重建。

注意：仓库的 `.gitignore` 忽略 `*.ykb`，提交时须 `git add -f`。
