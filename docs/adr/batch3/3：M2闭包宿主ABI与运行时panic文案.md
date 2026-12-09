# 003 M2闭包宿主ABI与运行时panic文案

日期 2026-12-09。

## 背景

M2 四期引入统一 `YkClosure`，后续 Win32/D3D11 UI 框架的事件回调都要由宿主持有并调用 YaniKo 闭包，需要提前定下宿主侧的公开 ABI。三期引入 `!!`、`as`、`lateinit` 等运行时检查，双模用例要逐字比对输出，`panic` 文案需要固定。

## 决定

1. **宿主调用闭包进 `runtime.h`**：
   - 新增不透明类型 `YkClosure` 与 `YkStatus yk_closure_call(YkSpace* space, YkClosure* closure, void* args, void* ret)`。
   - 参数/返回值帧采用与 `@Native` 一致的 C 布局约定；VM 创建与 AOT 创建的闭包对宿主无差别。
   - 宿主在一次调用之外继续持有闭包时，必须先 `yk_root_add` 登记，用完 `yk_root_remove`。
   - 宿主经 `@Native` 回调中调用闭包时，闭包内 `panic` 照 [B1-6](../batch1/6：语言特性与错误处理边界.md) 外部帧规则终止进程；宿主直接从顶层调用时按常规回卷并返回 `YK_ERR_PANIC`。
   - 宿主把 C 函数包装成 YaniKo 闭包、`bind.hpp` 的便利封装，留给 M6 前“宿主对象的构建与转换”专题。
2. **运行时 `panic` 固定文案**（VM 与 AOT 逐字一致）：
   - `!!` 失败：`null assertion failed`
   - `as` 失败：`cannot cast 'X' to 'Y'`（`X` 为运行期类型名，`Y` 为目标类型名）
   - `lateinit` 未初始化：`lateinit property 'x' has not been initialized`

## 为什么不选别的

- **不把闭包调用接口留到 M6**：闭包是宿主回调的唯一载体，M2 混跑验收本身就要求宿主经 `@Native` 接收并调用闭包；推迟只会让测试依赖 `aot.h` 内部接口，之后再迁移。
- **不在本期开放宿主创建闭包**：涉及宿主对象生命周期、`user_data` 释放与 Finalizer 的关系，和原生包装对象的公开形态是同一个问题，应一并设计。
- **文案不照搬 Kotlin 的异常类名**：YaniKo 没有异常体系，只保留可读的英文描述。

## 代价

- `runtime.h` 多一个公开类型与函数，M6 定稿前改动需走 ADR。
- 宿主持有闭包须手动登记根，忘记登记会在下一轮 GC 后悬垂；`host_tests` 需在 GC 压力模式下覆盖。
