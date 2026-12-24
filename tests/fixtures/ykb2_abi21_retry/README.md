# M6 第七批真实旧产物样本（T02 / B8-11）

本目录保存第七批续修改动生成端之前，由旧生成端真实编译的产物，用于验证 `.ykb` 主版本迁移与运行时 ABI 迁移后的执行前拒绝。不得用改头或截尾的当前产物代替。

## 输入源码

`retry.yk`（第二轮复审的复现程序 `build/recheck-78ae/retry.yk` 原样复制）：失败装载时把 `Probe` 交给宿主保活后 `panic`，宿主以同一产物重装。

## 产物与来源

| 文件 | 版本 | 生成端 | 说明 |
| --- | --- | --- | --- |
| `retry_v2_0.ykb` | `.ykb 2.0` | 第二至六批工作树（与提交 `747c386` 同协议） | 第二轮复审原件 `build/recheck-78ae/retry.ykb/retry.ykb`，内嵌源码路径为 `build/recheck-78ae/retry.yk` |
| `retry_v2_1.ykb` | `.ykb 2.1` | 提交 `91fabbd` | 第七批（带成员路由标记）的生成端 |
| `retry_abi21_x64.ykn` | 运行时 ABI 21 | 提交 `91fabbd` | x64 原生映像 |

SHA-256：

```
b1e5618adf4c1ef0985abac134a2d250b219f08531fc82b2c1b78fa49156b8cc  retry_v2_0.ykb
f7891e6889c4b4e467594674c6ee772bfba993bd00d5ec33a86222a6239bbf6d  retry_v2_1.ykb
56acaec6b380d9b1b26f3cee6ec3c71a913aac504d36d517b1e69c8dfbeff674  retry_abi21_x64.ykn
20433b7ab034378657116935553f05196fd62d5a20228805c9429fa27e512246  retry.yk
```

## 重建步骤

`retry_v2_0.ykb`：检出 `747c386`，以 Release x64 构建 `yani.exe` 后在仓库根目录执行

```powershell
yani.exe build build/recheck-78ae/retry.yk --bytecode --out build/recheck-78ae/retry.ykb
```

`retry_v2_1.ykb` 与 `retry_abi21_x64.ykn`：检出 `91fabbd`，以 Release x64 构建后在 `retry.yk` 所在目录执行

```powershell
yani.exe build retry.yk --bytecode --out ykb
yani.exe build retry.yk --aot --target x64 --out ykn
```

## 期望

`.ykb 2.x` 不带执行资格、构造状态与表示契约所需的信息（见 B8-11），冷装载与热替换都在读取版本相关内容前拒绝；ABI 21 映像在初始化前拒绝。

注意：仓库的 `.gitignore` 忽略 `*.ykb`，提交时须 `git add -f`。
