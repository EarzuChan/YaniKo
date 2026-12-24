# M6 第十二轮整改前真实旧产物样本（Z01 / B8-11）

本目录保存在修复 Z01 并改动生成端之前，由 `f0abbed` 的真实编译器（`.ykb 8.0` / 运行时 ABI 27）产出的样本，用于验证升级至 `.ykb 9.0` 与运行时 ABI 28 后在读取版本相关内容或执行初始化前拒绝旧产物。不得用改头或截尾的当前产物代替。

## 输入源码

- `z01_when_v1.yk` / `z01_when_v2.yk`：`make<A: AnyRef, B: AnyRef>` 内 `val x = when (val h = Hold(a)) { else -> h.get(1) }` 改为 `Hold(b)`，且闭包写入 `c.v = y` 改为 `c.v = x`。两版 `x` 的捕获键都被写成 `#tp:O0:#tp:O0`，即被调类 `Hold<V>` 自己的形参。
- `z01_owner_v1.yk` / `z01_owner_v2.yk`：同一改动放进 `class Own<P: AnyRef, Q: AnyRef>` 的方法，来源由 `q` 改为 `p`。旧键 `#tp:O0` 实际来自 `Q`，字面却与修复后 `P` 的正确键完全相同，旧产物也没有未证标志。
- `z01_field_v1.yk` / `z01_field_v2.yk`：`class Two<T: AnyRef, U: AnyRef>` 的委托字段 `val f by Ref(t)` 改为 `by Ref(u)`。字段的错误来源已哈希进 `mig_layout_hash` 与 `rep_hash`，运行期无法从旧哈希识别。

## 产物与来源

| 文件 | 版本 | 生成端 | 说明 |
| --- | --- | --- | --- |
| `z01_when_v1_v8_0.ykb` | `.ykb 8.0` | `f0abbed` | `z01_when_v1.yk` 字节码 |
| `z01_when_v2_v8_0.ykb` | `.ykb 8.0` | `f0abbed` | `z01_when_v2.yk` 字节码 |
| `z01_owner_v1_v8_0.ykb` | `.ykb 8.0` | `f0abbed` | `z01_owner_v1.yk` 字节码 |
| `z01_owner_v2_v8_0.ykb` | `.ykb 8.0` | `f0abbed` | `z01_owner_v2.yk` 字节码 |
| `z01_field_v1_v8_0.ykb` | `.ykb 8.0` | `f0abbed` | `z01_field_v1.yk` 字节码 |
| `z01_field_v2_v8_0.ykb` | `.ykb 8.0` | `f0abbed` | `z01_field_v2.yk` 字节码 |
| `z01_when_v1_abi27_x64.ykn` | ABI 27 (`x64`) | `f0abbed` | `z01_when_v1.yk` 原生模块 |
| `z01_when_v2_abi27_x64.ykn` | ABI 27 (`x64`) | `f0abbed` | `z01_when_v2.yk` 原生模块 |
| `z01_owner_v1_abi27_x64.ykn` | ABI 27 (`x64`) | `f0abbed` | `z01_owner_v1.yk` 原生模块 |
| `z01_owner_v2_abi27_x64.ykn` | ABI 27 (`x64`) | `f0abbed` | `z01_owner_v2.yk` 原生模块 |
| `z01_field_v1_abi27_x64.ykn` | ABI 27 (`x64`) | `f0abbed` | `z01_field_v1.yk` 原生模块 |
| `z01_field_v2_abi27_x64.ykn` | ABI 27 (`x64`) | `f0abbed` | `z01_field_v2.yk` 原生模块 |

SHA-256：

```text
7F87138655D7D2881FD88B6E7659F01D6A4A18B3F183869EB42FC57B6ACBA292  z01_field_v1_v8_0.ykb
147D8DEB648EFA68DCAE3D8AF5C6AB1D2D5D9EE80D00382FA334B8AA98CA84FD  z01_field_v1.yk
BF3FE82E371C8D12345F995573A2CB4B9B90A05DBB84402CAD136B7CF574F25C  z01_field_v2_v8_0.ykb
8D6611D8479561ED643FB73CCB2D7168F9A34C3C919C0F563B87F41110EFA2ED  z01_field_v2.yk
6895961EF7DDED25C0050E9DFE56EF4581B5DAFF8ED421E59A8588B673E315D7  z01_owner_v1_v8_0.ykb
DBDC3EC5BAA43F6FF2802084A2632A83031644C9EDA1F2F587729A5FAA506DB6  z01_owner_v1.yk
7D5156D09BCD90672FBE44DA5CB2863A4DEC6BDBA6534609DE16EBEA086D71DE  z01_owner_v2_v8_0.ykb
B3935FF196227681F0EDCF1E8B55D48DF8BE0B6C7E8A546297FB20B9D1CBF255  z01_owner_v2.yk
4D5A522BA54352246134342FD076BDF69176DCBB417BF2FDF74B4F9960B81182  z01_when_v1_v8_0.ykb
669A3F47267AAC804AE594C4F2FFBE88AE475BA43E597A57D117EE5A9A118480  z01_when_v1.yk
5C436DA003FB01A6E794D367B887AA65B16C5BD5AA9F6F72CA8408575D2C70C0  z01_when_v2_v8_0.ykb
41EA09F05E39A32F83344BA3CB3DBA90183D5D8FEB5B556F0574FDC81EA330E0  z01_when_v2.yk
96E26C5E92CD5BD1F5054711E26E951DD6388D99CFCBB6B7697998AEDC7BC1D6  z01_when_v1_abi27_x64.ykn
6D1C436E8A8BBD24CA67A64289C63E847BD15AF72A6B532B7DC7416F981E5B4C  z01_when_v2_abi27_x64.ykn
E6B8B01132B85CDA43579110555E4F239DE1A4C540FA83ACD291AC02761FC0AD  z01_owner_v1_abi27_x64.ykn
9D9654211E6DF2645ECB39B6B1349BE2FE1906F7D059F3E633F12027DAAC8342  z01_owner_v2_abi27_x64.ykn
9DED57ED596BCDA696E693786BB6B764EC910469C134CDA52F48F91F932D892A  z01_field_v1_abi27_x64.ykn
A81E7C2DBE751A9B8955CD997E22F23F020A3A48CB1A2F0AD4EBF141F97F750F  z01_field_v2_abi27_x64.ykn
```

## 生成环境

字节码由 `f0abbed` 的 `ykc` 源码在 Linux aarch64 上以 Clang 20.1.8 构建后，经 `yk_compile` 直接产出：模块名 `zz`、文件名 `zz.yk`、`YK_COMPILE_BYTECODE`、`YK_ARCH_X64`。`-O0` 与 `-O1` 两份编译器的输出逐字节一致。

该构建对源码只有两处等价处理，均未进入仓库：内嵌标准库源码头由脚本生成；`coerceExprToType(std::move(he.body), …, he.body->loc, …)` 改为先取出位置再调用。后者依赖实参求值顺序，在 MSVC 下可用，Clang 从左到右求值时会先移走 `he.body` 再解引用空指针。

ABI 27 x64 `.ykn` 样本由 `f0abbed` 的 Windows x64 Release `yani.exe` 实地编译产出并经 SHA-256 核对后冻结入仓，已在 `tests/host/batch7r_artifact_tests.cpp` 中完成文件与内存双路径拒绝回归。

## 重建步骤

使用 `f0abbed` 构建的 Windows x64 Release `yani.exe`，分别在包含 `yaniko.module.yaml`（`name: zz` / `version: 0.1.0`）与 `src/zz.yk`（对应本目录 `.yk` 文件）的目录上执行：

```powershell
yani.exe build <dir> --bytecode --out out_vm
yani.exe build <dir> --aot --target x64 --out out_aot
```

Windows 重建的字节码可能因源文件路径等元数据与本目录逐字节不同，应比对捕获键而非文件哈希。

## 期望

`.ykb 8.0` 可能把被调声明的形参当成调用方的来源，冷装载与热替换均在读取版本相关内容或执行初始化前拒绝并提示重建。

注意：仓库的 `.gitignore` 忽略 `*.ykb`，提交时须 `git add -f`。
