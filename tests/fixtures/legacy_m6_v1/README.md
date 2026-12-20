# M6 初审基线真实旧版产物样本（R12 / B8-11）

本目录保存由初版 M6 生成端（提交 `78ae01c`，产物协议与初审基线 `3393a85` 一致：`YK_RUNTIME_ABI_VERSION = 16`、`.ykb 1.4`、`YK_YKLIB_FORMAT_VERSION = 1`）真实编译打包的二进制产物，专用于验证版本迁移与执行前拒绝逻辑（禁止以仅手工篡改头部字节的当前版产物充当历史产物）。

## 输入源码

`yaniko.module.yaml`：

```yaml
name: legacypkg
version: 0.1.0
targets: [x64, arm64]
```

`src/Lib.yk`：

```kotlin
namespace legacypkg

public var sideEffectCount: Int = 99
public fun answer(): Int = 42
public inline fun twice(x: Int): Int = x * 2
```

## 生成命令与复现步骤

在工作树检出 `78ae01c`（或 `3393a85`）并以 Release x64 构建 `yani.exe` 后执行：

```powershell
yani.exe build <pkg_dir> --bytecode --out <out_dir>
yani.exe build <pkg_dir> --aot --target x64 --out <out_dir>
yani.exe build <pkg_dir> --aot --target arm64 --out <out_dir>
yani.exe pack <pkg_dir> --target x64,arm64 --out legacypkg_fmt1.yklib
```

产出文件：

- `legacypkg_v1_4.ykb`：真实 `.ykb 1.4` 字节码产物（冷装载与热替换均须在读取版本相关节或执行初始化前拒绝）。
- `legacypkg_abi16_x64.ykn`：真实 ABI 16 Windows x64 `.ykn` 原生映像（文件装载与内存字节装载均须在初始化前拒绝）。
- `legacypkg_abi16_arm64.ykn`：真实 ABI 16 Windows ARM64 `.ykn` 原生映像。
- `legacypkg_fmt1.yklib`：真实格式 1 `.yklib` 预编译契约包（无源码编译消费、包校验、字节码/AOT 提取与直接空间装载均须拒绝）。
