# 002 M2一期GC控制面与FinalizerABI

日期 2026-12-09。

## 背景

M2 一期需要把 M1 的 GC 骨架替换为真实的非移动标记-清除回收器，并向宿主提供控制与观测接口、为原生包装对象提供 Finalizer 兜底机制，同时避免公开 API 在未来引入增量回收时被迫破坏二进制兼容。

## 决定

1. **GC 控制面进 `runtime.h`**：
   - `yk_gc_collect(YkSpace* space)` 立即执行一轮完整标记-清除。
   - `yk_gc_step(YkSpace* space, size_t work_budget)` 保留 `work_budget` 参数预留给未来增量步进；本期传 `0`（或任意值）时在活跃堆字节达到自适应阈值时执行一轮完整收集并返回 `1`，否则返回 `0`。
   - `yk_gc_stats(const YkSpace* space, YkGcStats* out_stats)` 查询当前活跃对象数、活跃字节数、累计分配与回收字节数、GC 次数及当前触发阈值等统计。
   - `yk_space_set_gc_stress(YkSpace* space, int enabled)` / `yk_space_get_gc_stress(const YkSpace* space)` 控制是否每次 `yk_alloc` 先触发一轮完整回收（`yk_space_create` 默认读取环境变量 `YK_GC_STRESS=1`）。
2. **Finalizer 仅传原生指针且在空间销毁时一并兜底**：
   - 仅原生包装对象（不透明类型 `YK_TYPE_NATIVE_WRAPPER`，创建接口暂放 `aot.h`）可绑定 `YkFinalizerFn`，签名为 `void (*)(void* native_ptr)`，不传入 `YkSpace*` 也不传入 GC 对象指针，防止在回调内误分配或访问其他 GC 对象。
   - 清扫阶段及 `yk_space_destroy` 释放堆块前，对不再存活或残留的带 Finalizer 包装对象依次调用其 Finalizer（不保证调用顺序），回调期间禁止分配内存或访问 `YkSpace`。

## 为什么不选别的

- **不定义无参数的 `yk_gc_step(YkSpace*)`**：后续若改为分步三色标记-清除时无法在不改签名或新增接口的情况下传递步进工作量预算。
- **不把 `YkSpace*` 或 GC 对象指针传给 `YkFinalizerFn`**：从签名上阻断回调访问其他 GC 对象与触发重入分配的可能，避免对象复活与悬垂。
- **`yk_space_destroy` 不跳过 Finalizer**：若空间销毁时不清理残留包装对象，宿主在空间卸载场景下必然漏释放底层原生资源，测试也难以验证 100% 清理。

## 代价

- 本期 `yk_gc_step` 在未改成真正增量标记前忽略 `work_budget` 的细粒度切分。
- 原生包装对象销毁时若顺序存在依赖，不能依赖 Finalizer 顺序，必须用 `defer` 或宿主显式清理。
