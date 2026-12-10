# 007 可空值类型与带标签联合体精确GC扫描

日期 2026-12-10。

## 背景

M2 三期引入值类型可空 `T?`（布局 `{ T value; uint8_t has }`）与带负载 `enum`（布局 `{ uint32_t tag; union { ... } }`），二者都可能包含引用字段，且可任意嵌套并嵌入 `struct`、`InlineArray`、`class` 与模块全局变量中。若继续只靠扁平无条件的 `ref_offsets` 扫描，会把 `enum` 未激活变体的整型负载或未激活 `T?` 的字节误当作堆指针解引用，导致崩溃或错误保活。

## 决定

1. **在 `YkTypeDesc` 增加条件扫描元数据**（声明在 [aot.h](../../../include/yaniko/aot.h)）：
   - 新增 `YkGcSubField { uint32_t offset; uint32_t count; uint32_t stride; const YkTypeDesc* desc; }`，描述嵌在 `struct` / `class` / `enum` 变体 / 全局变量块内的条件值类型字段或连续数组元素（`count == 1, stride == 0` 表示单字段，`count == N, stride == sizeof(Elem)` 表示定长数组）。
   - 新增 `YK_TYPE_NULLABLE_VALUE`：`nullable_has_offset` 记录 `has` 字节偏移，`elem_desc` 指向内部值类型 `T` 的描述符（`value` 始终位于偏移 `0`）。同时要求把 `T?` 置为 `null` 时对整个槽位清零，双保险防止脏字节残留。
   - 新增 `YK_TYPE_ENUM`：`enum_variant_count` 与 `enum_variants`（`YkEnumVariantGcDesc { ref_offset_count, ref_offsets, sub_field_count, sub_fields }`）按变体 `tag` 索引（`tag` 固定位于偏移 `0` 的 `uint32_t`）。
   - `YK_TYPE_ARRAY`（`InlineArray<T, N>`）支持直接通过 `array_len`、`elem_stride` 与 `elem_desc` 迭代扫描，不再为大定长数组展开上千项 `ref_offsets`。
2. **单套递归值扫描函数驱动堆、全局与 VM**：
   - `ykrt_core` 实现 `ykrt_gc_scan_value(const void* base, const YkTypeDesc* td, YkRootVisitFn visitor, void* ctx)`（经 `vm_bridge.h` 向 `ykrt_vm` 共享）：
     - 引用类型直接读取 `void*` 回调 `visitor`；
     - `YK_TYPE_NULLABLE_VALUE` 先读 `has != 0` 再扫描 `base` 上的 `elem_desc`；
     - `YK_TYPE_ENUM` 先读 `uint32_t tag`，仅按 `enum_variants[tag]` 的 `ref_offsets` 与 `sub_fields` 扫描当前激活变体；
     - `YK_TYPE_STRUCT` / `YK_TYPE_ARRAY` 先扫直接 `ref_offsets`，再循环迭代 `sub_fields` 或 `array_len`。
   - 堆对象（`class` / 捕获环境）、`YkModuleDesc` 的新增全局条件表 `global_sub_fields`、以及 `ykrt_vm` 的 `vm_scan_roots`（`globals`、`global_agg_mem` 与活跃帧 `agg_stack`）全部复用同一套规则。
3. **AOT 栈帧使用 `YkFrame::typed_roots`**：
   - 纯引用指针局部变量与只含无条件引用的普通 `struct` 继续走 `YkFrame::roots`（保留 C 编译器对普通指针的寄存器优化与零间接开销）。
   - 包含 `T?` 或 `enum`（含经 `struct` / `InlineArray` 嵌套）的局部值类型，在函数入口将 `{ &local, &ykc_td_T }` 登记进 `YkFrame` 的 `typed_roots`（`ntyped_roots`），并维持入口 `= {0}` 清零；GC 栈扫描遍历 `typed_roots` 时直接调用 `ykrt_gc_scan_value`。
4. **栈安全保障**：语言禁止 `struct` 与 `enum` 直接或间接递归定义，值嵌套深度静态有界；`InlineArray` 在迭代循环内扫描，发现的所有堆指针均压入显式堆标记栈 `gc_mark_stack` 迭代展开，不会引发 C 栈溢出。

## 为什么不选别的

- **每次分配前由 C11 `emitSyncRoots` 展开 `if (tag == ...)` / `for` 写进扁平 `ykc_roots[]`**：对 `InlineArray<Enum, 1000>` 会生成巨量拷贝循环与栈槽膨胀，且使 AOT 局部变量和堆/VM 扫描各自维护一套逻辑。
- **把带引用的 `enum` / `T?` 装箱进 GC 堆**：违背值类型零装箱原则，也会破坏与 C 布局一致的 `@Native` / `@Extern` 传递能力。
- **保守式扫描联合体**：64 位整数负载或残留数据仍可能伪造指针或造成对象泄漏。

## 代价

- `YkTypeDesc`、`YkModuleDesc` 与 `YkFrame` 各增加少量元数据字段（纯 C 结构体末尾扩展，兼容既有 `0` 填充初始化）。
- AOT 函数中含 `T?` 或 `enum` 的局部值类型因在入口取址入 `typed_roots` 而固定在栈帧内存中，但仅影响真正含有条件引用负载的类型。
