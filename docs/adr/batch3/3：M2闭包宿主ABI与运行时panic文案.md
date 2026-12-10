# 003 M2闭包宿主ABI与运行时panic文案

日期 2026-12-09。

## 背景

M2 四期引入统一 `YkClosure`，后续 Win32/D3D11 UI 框架的事件回调都要由宿主持有并调用 YaniKo 闭包，需要提前定下宿主侧的公开 ABI。三期引入 `!!`、`as`、`lateinit` 等运行时检查，双模用例要逐字比对输出，`panic` 文案需要固定。

## 决定

1. **宿主调用闭包进 `runtime.h`**：
   - 新增不透明类型 `YkClosure` 与 `YkStatus yk_closure_call(YkSpace* space, YkClosure* closure, void* args, void* ret)`。
   - 参数/返回值帧采用与 `@Native` 一致的 C 布局约定；VM 创建与 AOT 创建的闭包对宿主无差别。
   - 宿主在一次调用之外继续持有闭包时，必须先 `yk_root_add` 登记，用完 `yk_root_remove`。
   - 宿主经 `yk_closure_call` 调用闭包时（无论从宿主顶层调用还是从 `@Native` 回调内部重入），都各自建立回卷入口并记录当前 `native_depth` 水位；闭包内 `panic` 只回卷到本次 `yk_closure_call` 并返回 `YK_ERR_PANIC`，严禁穿过外部原生帧回到更外层 YaniKo 代码（与 `yk_space_call` 及 [B2-4](../batch2/4：原生函数表空间隔离与外部帧计数回卷.md) 一致）。若 `@Native` 函数自身直接调用 `yk_panic` 而未穿过重入边界，仍照 [B1-6](../batch1/6：语言特性与错误处理边界.md) 终止进程。
   - 宿主把 C 函数包装成 YaniKo 闭包、`bind.hpp` 的便利封装，留给 M6 前“宿主对象的构建与转换”专题。
2. **运行时 `panic` 固定文案**（VM 与 AOT 逐字一致）：
   - `!!` 失败：`null assertion failed`
   - `as` 失败：`cannot cast 'X' to 'Y'`（`X` 为运行期类型名，运行期值为 `null` 时 `X` 为 `null`；`Y` 为源码中写出的目标类型名）
   - `lateinit` 未初始化：`lateinit property 'x' has not been initialized`

## 为什么不选别的

- **不把闭包调用接口留到 M6**：闭包是宿主回调的唯一载体，M2 混跑验收本身就要求宿主经 `@Native` 接收并调用闭包；推迟只会让测试依赖 `aot.h` 内部接口，之后再迁移。
- **在 `@Native` 回调内对 `yk_closure_call` 照样建回卷入口**：`@Native` 内部本来就能通过 `yk_space_call` 重入 YaniKo 并拦截内层 `YK_ERR_PANIC`；`yk_closure_call` 保持同一水位语义，既满足 B1-6“不穿越外部原生帧回卷到外层 YaniKo”的硬约束，又让宿主 ABI 一致可预期。
- **文案不照搬 Kotlin 的异常类名**：YaniKo 没有异常体系，只保留可读的英文描述。

## 代价

- `runtime.h` 多一个公开类型与函数，M6 定稿前改动需走 ADR。
- 宿主持有闭包须手动登记根，忘记登记会在下一轮 GC 后悬垂；`host_tests` 需在 GC 压力模式下覆盖。
