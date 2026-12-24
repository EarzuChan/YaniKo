# M6 第十三轮整改前真实旧产物样本（R13 / B8-11）

本目录保存在修复第十三轮共享泛型体更新类型安全漏洞并升级 `.ykb` 主版本之前，由未改动的基线 `19eb779` 的 Windows x64 Release `yani.exe`（`.ykb 9.0` / 运行时 ABI 28）实地编译产出的样本，用于验证升级至 `.ykb 10.0`（运行时 ABI 维持 28）后在读取版本相关内容或执行初始化前拒绝旧字节码产物。不得用改头或截尾的当前产物代替。

## 输入源码

- `closure_v1.yk` / `closure_v3.yk`：`make<A: AnyRef, B: AnyRef>` 的共享闭包体由 `c.v = b` 改为 `c.v = a`，同时将 `held` 的静态实例化改为 `make<Item, Item>`。`.ykb 9.0` 产物不包含 `YK_YKB_FFLAG_UNPROVEN_BODY` 标志位，若允许旧 `.ykb 9.0` 进入新 VM，热替换时会被误信为已证体更新。
- `interface_v1.yk` / `interface_v3.yk`：`class Worker<A: AnyRef, B: AnyRef> : Job` 的共享方法 `run()` 体由 `c.v = b` 改为 `c.v = a`，同时将 `held` 的静态实例化改为 `Worker<Item, Item>`。同样缺少 `YK_YKB_FFLAG_UNPROVEN_BODY` 证据。

## 产物与来源

| 文件 | 版本 | 生成端 | 说明 |
| --- | --- | --- | --- |
| `closure_v1_v9_0.ykb` | `.ykb 9.0` | `19eb779` | `closure_v1.yk` 字节码 |
| `closure_v3_v9_0.ykb` | `.ykb 9.0` | `19eb779` | `closure_v3.yk` 字节码 |
| `interface_v1_v9_0.ykb` | `.ykb 9.0` | `19eb779` | `interface_v1.yk` 字节码 |
| `interface_v3_v9_0.ykb` | `.ykb 9.0` | `19eb779` | `interface_v3.yk` 字节码 |

SHA-256：

```text
EF8AE158DADAE51D96929A16ACA208D2F97D5FE79201B7A8DAD07A131FAEB8D9  closure_v1_v9_0.ykb
13136D035AD4504AE4DC62A6C4D37380D8D22B3CF3DEF28742ED34158F29710F  closure_v3_v9_0.ykb
CA89934F02F019D81EE7F175D38F103E7C2F4638165788C0E8A9052F3CFD5D4E  interface_v1_v9_0.ykb
6173779D295133CEED988F5F3DC1561A7B06FF080921512F1876F51A06721316  interface_v3_v9_0.ykb
```

## 生成环境与重建步骤

使用未改动基线 `19eb779` 构建的 Windows x64 Release `yani.exe`，分别在包含 `yaniko.module.yaml`（`name: demo` / `version: 0.1.0`）与 `src/Demo.yk`（对应本目录 `.yk` 文件）的目录上执行：

```powershell
yani.exe build <dir> --bytecode --out out_vm
```

本轮未改动 AOT 原生模块格式、对象布局或运行时 ABI（`YK_RUNTIME_ABI_VERSION` 维持 `28`），因此不需冻结新的 `.ykn` 旧样本。

## 期望

`.ykb 9.0` 产物缺少共享泛型体关系未证标记 `YK_YKB_FFLAG_UNPROVEN_BODY`，冷装载（文件与字节）与热替换均在 8 字节头部校验阶段拒绝，报错同时包含旧版本 `9.0`、当前版本 `10.0` 及 `rebuild` 提示。

注意：仓库的 `.gitignore` 忽略 `*.ykb`，提交时须 `git add -f`。
