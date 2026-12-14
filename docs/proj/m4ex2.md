# M4ex2 任务清单：一等定长数组 `Array<T>`、零拷贝切片 `Slice<T>`、零值初始化与互操作属性全拼化

承接 [ROADMAP.md](ROADMAP.md) 的 M4ex2、[语言规范](../LANG.md)、[架构地图](../ARCHITECTURE.md)、[M4ex 任务清单](m4ex.md) 及相关 ADR（重点：[B3-5](../adr/batch3/5：泛型值类型特化与引用类型共享.md)、[B3-7](../adr/batch3/7：可空值类型与带标签联合体精确GC扫描.md)、[B4-2](../adr/batch4/2：@External直接互操作与原生回调后置.md)、[B5-2](../adr/batch5/2：std独立模块、两层命名空间与Boxed改名.md)、[B6-3](../adr/batch6/3：一等Array与Slice切片、零值初始化及互操作属性全拼化.md)）。本期决策已写入 `docs/adr/batch6/`（与 M4ex、M5 共用 `batch6`，不单独封存）。

> **本期原则**：
> - **一次性拨乱反正，不留旧名别名**：`@External` 参数属性一次性切至 `@Pointer`、`@MutablePointer`、`@WideString`、`@CString`；数组体系一次性拉齐 `InlineArray<T, N>` + `Array<T>` + `ArrayList<T>` + `Slice<T>` / `MutableSlice<T>`。
> - **物理共用 `YkRawArray`，类型层严守空安全边界**：公开的 `Array<T>` 与 `std` 内部的 `RawArray<T>` 在运行时均为 `YkRawArray*`（1 次指针解引用、零外层包装对象），但公开 `Array<T>` 强制全槽位合法初始化且生命周期内永不清零为非法态，内部 `RawArray<T>` 专供扩容容器管理未初始化空余容量。
> - **双模同构同步跑通**：所有新增原语、虚表合成、循环降级、VM 堆内嵌聚合原地读写及 `@External` 切片互操作，在 `.ykb` 解释器与 `.ykn` C11 AOT 双后端同步实现并通过一致性与 `YK_GC_STRESS=1` 回归。
> - **不越界**：不提前介入 M5 编译器插件接口（`plugin.h`）或 M6 `.yklib` / 热替换。

---

## 开工裁决

1. **不设 `ByteArray` / `IntArray` 等专用数组类或 `typealias`**：依托值类型泛型零装箱平铺，二进制与 IO 缓冲统一直接使用 `Array<UByte>`（及 `Slice<UByte>` / `MutableSlice<UByte>`），利用编译器已有的具体泛型实参接收者扩展机制在其上挂载 UTF-8 编解码与大小端整数读写 API。
2. **引入静态“零值合法类型”与 `zeroed<T>()`**：对数值、`Boolean`、`Char`、`Unit`、任意 `T?`、元素零值合法的 `InlineArray<T, N>`，以及所有存储字段递归零值合法、无 `init` 块、无字段默认初值（含主构造 `= expr` 默认值与体内字段初值）且调用处对全字段及主构造器（无 `private` / 不可见构造器封装限制）均可见的 `struct`，开放 `zeroed<T>()`、`Array<T>(size)`（`O(1)` 清零分配）与 `InlineArray<T, N>()`。
3. **内容相等（`==`）与引用身份（`===`）职责统一**：`Array<T>`、`Slice<T>`、`MutableSlice<T>`、`ArrayList<T>`、`HashSet<T>`、`HashMap<K, V>` 的 `==` / `hashCode` 全部按元素内容计算；判断引用容器是否为同一堆对象直接使用语言既有的 `===` / `!==`；`List<T>` 额外提供跨实现的 `contentEquals(other: List<T>)`。
4. **全面采用 Kotlin 全拼命名风格**：切片定名为 `Slice<T>` 与 `MutableSlice<T>`；`@External` 参数内置属性更名为 `@Pointer`、`@MutablePointer`、`@WideString`、`@CString`。
5. **长度边界**：`Array<T>`、`Slice<T>`、`MutableSlice<T>` 均支持 `size >= 0`（`size < 0` 或区间越界触发 `panic`）；`InlineArray<T, N>` 维持编译期常量 `N >= 1`。

---

## 已定口径

- **`Array<T>` 的类型表示、虚表与跨模块归属**：
  - 公开 `Array<T>` 在 `ykrt` 中直接复用 `YkRawArray`（`YK_TYPE_RAW_ARRAY`，`header` + `length` + 按 `elem_align` 对齐的 `data_offset` + 连续元素区，天然兼容 `@Align(N)` 高对齐 `struct` 元素与 [B3-7](../adr/batch3/7：可空值类型与带标签联合体精确GC扫描.md) 条件 GC 扫描）；`std` 内部保留 `RawArray<T>` 作为仅供动态容器使用的低层未初始化缓冲视图。
  - 按 [B3-5](../adr/batch3/5：泛型值类型特化与引用类型共享.md) 规范化：引用类型实参共享规范实例 `Array<AnyRef>`（由 `std` 生成并导出 `YkTypeDesc`、`base_vtable` 与 `List<AnyRef>` 的 `itable`），值类型实参在各使用方模块特化生成 `static` 描述符与 `List<T>` 的 `itable` 桩；运行期类型名对值类型实参写 `Array<Int>`、对共享引用实参写 `Array<*>`（与 `ArrayList<*>` 一致）。
  - 构造与优化：`Array<T>(size) { i -> ... }` 校验 `size >= 0` 后分配并按下标顺序填充（若初始化期间发生 GC，未填槽位为已清零字节，对条件 GC 扫描器 100% 安全）；当初始化 Lambda 体为无副作用的纯零字面量（`0` / `0u` / `0f` / `0.0` / `false` / `null` / `Unit` / `zeroed<T>()`）或调用无初始化器 `Array<T>(size)` 时，直接省去初始化循环；`arrayOf(e0, e1, ...)` 与 `emptyArray<T>()` 直接产出 `Array<T>`；`listOf(...)` 与 `vararg` 参数底层直接由 `Array<T>` 承载，`*xs` 展开同时支持 `List<T>`（含 `Array<T>`）、`Slice<T>` 与 `MutableSlice<T>`。
- **`rawArrayClear` 与动态集合瘦身**：
  - 在 `ykrt` / `aot.h` / VM 补充 `yk_raw_array_clear(YkSpace* space, YkRawArray* arr, int32_t offset, int32_t count)`（校验区间合法后 `memset` 清零对应元素字节），向 `std` 暴露 `internal fun <T> rawArrayClear(arr: RawArray<T>, offset: Int, count: Int)`。
  - 移除 `ArrayList` 的 `zeroSlot`、`HashSet` 的 `zeroEntry`、`HashMap` 的 `zeroKey` / `zeroVal` 字段，删除元素或缩容清理槽位时统一调用 `rawArrayClear`。
- **`Slice<T>` 与 `MutableSlice<T>` 设计口径**：
  - 在 `std` 中定义为 16 字节 `public struct`（字段：`backing: Array<T>`, `offset: Int`, `size: Int`，构造时校验 `0 <= offset`、`0 <= size` 且 `offset + size <= backing.size`）。
  - `MutableSlice<T>` 的 `public operator fun set(index: Int, element: T)` 不修改结构体自身字段，故**不标** `mutating`，使 `val s: MutableSlice<T>` 亦可直接写入元素并支持值类型元素的“取出-修改-写回”（`s[i].x = 1` / `s[i].scale(2f)`）；确认前端左值展开对 `val` 结构体接收者上的非 `mutating` `operator fun set` 正常放行。
  - `ArrayList<T>` 提供 `toArray(): Array<T>`；对于零拷贝切片 `asSlice(): Slice<T>` / `asMutableSlice(): MutableSlice<T>`（或子区间重载），前端静态校验元素类型 `T` 必须为零值合法类型（内部经受控原语将底层缓冲以当前 `[0, count)` 视图借出），若 `T` 含非空引用等非零值合法类型则编译报错。
- **`@External` 连续缓冲直传口径**：
  - `@Pointer` 支持：① 外部兼容纯值类型 `T` / `T?`；② 元素 `T` 为外部兼容纯值类型的 `Array<T>` / `Array<T>?` / `Slice<T>` / `Slice<T>?`。
  - `@MutablePointer` 支持：① 非空外部兼容纯值类型 `T`（须可写左值，栈拷贝写回）；② 元素 `T` 为外部兼容纯值类型的 `Array<T>` / `Array<T>?` / `MutableSlice<T>` / `MutableSlice<T>?`（不要求 `var` 左值，禁止只读 `Slice`）。
  - 双模调用路径：实参为 `null` 时传 `NULL`；非空 `Array` 传 `(uint8_t*)arr + arr->data_offset`，非空切片传 `(uint8_t*)backing + backing->data_offset + (size_t)offset * stride`；调用帧期间 `arr` 或 `slice` 值驻留当前帧 Shadow Stack / VM 寄存器根，无需额外拷贝。
- **`Array<UByte>` 与字节切片标准库底座**：
  - UTF-8 互转：`String.encodeToUtf8(): Array<UByte>`、`Array<UByte>.decodeToUtf8(): String`、`Slice<UByte>.decodeToUtf8(): String`、`MutableSlice<UByte>.decodeToUtf8(): String`（非法 UTF-8 序列按 [LANG.md 3.1](../LANG.md) 既有 `yk_string_new` 规则替换为 `U+FFFD`）。
  - 大小端整数与浮点读写及位转换（挂于 `Array<UByte>`、`Slice<UByte>`、`MutableSlice<UByte>`，写入仅限 `Array<UByte>` 与 `MutableSlice<UByte>`，越界 `panic`）：`Short` / `UShort` / `Int` / `UInt` / `Long` / `ULong` 与 `Float` / `Double` 的 `readInt16LE` / `readInt16BE`、`readUInt16LE` / `readUInt16BE`、`readInt32LE` / `readInt32BE`、`readUInt32LE` / `readUInt32BE`、`readInt64LE` / `readInt64BE`、`readUInt64LE` / `readUInt64BE`、`readFloat32LE` / `readFloat32BE`、`readFloat64LE` / `readFloat64BE` 与对应 `write*` 方法，开放 `Float.toRawBits()` / `Float.fromBits(bits)` 与 `Double.toRawBits()` / `Double.fromBits(bits)`，以及统一偏移+长度（`startIndex, count`）约定的 `copyInto`（返回目标）与 `fill`。
- **`Comparable` 与 `sort`**：所有数值标量、`Char` 与 `String` 内建实现 `Comparable<Self>` 及 `operator fun compareTo`（`String` 支持 `< <= > >=`，按 UTF-8 无符号字节 + `length` 的 `memcmp` 语义；`Float`/`Double` 运算符维持 IEEE 754、`compareTo` 采用 IEEE 全序 `-0.0 < +0.0` 且 `NaN` 最大）；`Array<T>` / `MutableSlice<T>` / `ArrayList<T>` 统一提供无参 `sort()`（`T : Comparable<T>`）与 `sortWith(comparator: (T, T) -> Int)`。
- **遍历降级、线性字符串构建与 VM 堆内嵌聚合原地读写**：
  - `for (x in expr)` 在前端/降级期识别 `Array<T>`、`Slice<T>`、`MutableSlice<T>`、`ArrayList<T>` 直接展开为下标循环（其中 `Array` / `Slice` / `MutableSlice` 缓存一次接收者与上界，`ArrayList` 每步与既有 `ListIndexIterator` 一致按当前 `size` 下标读取）。
  - 在 `std` 内提供基于 `RawArray<UByte>` 的轻量内部字节缓冲（`StringBuilder` 或内部拼接缓冲），重写 `Array` / `Slice` / `MutableSlice` / `ArrayList` / `HashSet` / `HashMap` 的 `toString()` 与 `joinToString()`，消除循环 `String +` 的 `O(n^2)` 分配。
  - 在 LIR 与 `ykrt_vm` 补充堆对象内嵌 `struct` / `InlineArray` 子字段与下标链的原地偏移地址读写路径（保持求值顺序、越界检查与值拷贝语义与 C11 后端完全一致），消除大尺寸内嵌 `InlineArray` 访问时的整块 `agg_stack` 往返拷贝。

---

## 一期：互操作属性全拼化、`zeroed<T>()` 零值体系、`rawArrayClear` 与 VM 堆内嵌聚合原地读写

- [x] **`@External` 参数属性全拼化迁移**：
  - 将 `ykc` 前端属性识别与报错文案中的 `@Ptr`、`@MutPtr`、`@WStr`、`@CStr` 一次性切换为 `@Pointer`、`@MutablePointer`、`@WideString`、`@CString`。
  - 同步更新 `tests/` 下的全部 `@External` 单测、负面诊断测试与双模用例。
- [x] **零值合法类型静态判定、`zeroed<T>()` 与 `InlineArray<T, N>()`**：
  - 在 `TypeChecker` 实现 `isZeroInitializableType`（覆盖标量、`T?`、`InlineArray` 及满足无 `init` / 无字段默认初值 / 调用处全字段可见且递归零值合法的 `struct`）。
  - 打通 `zeroed<T>()` 与无初始化器 `InlineArray<T, N>()` 的前端决议、HIR 内联克隆、LIR 降级及字节码/C11 双后端零初始化生成；补齐跨模块私有字段 `struct`、带 `init` 的 `struct`、非空引用与 `enum` 的负面编译报错单测。
- [x] **`rawArrayClear` 原语与集合 `zeroSlot` 清理**：
  - 在 `aot.h`、`ykrt_core`、`ykrt_vm`、LIR 与 C11 生成器补齐 `rawArrayClear` 原语；重写 `std/src/Collections.yk` 中 `ArrayList`、`HashSet`、`HashMap` 的槽位清理逻辑，删除全部 `zeroSlot` / `zeroEntry` / `zeroKey` / `zeroVal` 字段，在 `YK_GC_STRESS=1` 下验证已删引用可被及时回收。
- [x] **VM 堆对象内嵌聚合子元素原地偏移读写**：
  - 在 LIR 与 `ykrt_vm` 为 `class`（及单例/闭包捕获盒）内嵌的 `struct` / `InlineArray` 链式读取与赋值补齐原地偏移读写指令，消除整块聚合拷入 `agg_stack` 再整块写回的开销，新增大尺寸内嵌 `InlineArray` 双模一致性与求值顺序回归测试。

## 二期：一等 `Array<T>` 扶正、`listOf` / `vararg` 切换与 `for` 循环下标降级

- [x] **一等 `Array<T>` 前端、泛型共享/特化与双后端落地**：
  - 将 `Array<T>` 注册为公开一等泛型引用类型（底层映射 `YkRawArray`，支持 `size`、`isEmpty()`、`get`、`set`、`contains`、`indexOf`、`iterator()`、`copyInto`、`fill`、内容 `equals` / `hashCode` / `toString`）。
  - 实现 `Array<T>(size) { i -> ... }`、`Array<T>(size)`（零值合法类型 `O(1)` 分配 + 纯零常量 Lambda 折叠）、`arrayOf(...)`、`emptyArray<T>()`。
  - 为共享规范实例 `Array<AnyRef>`（归属 `std` 导出）与值类型特化实例 `Array<V>`（使用方 `static` 生成）合成 `base_vtable` 与 `List<T>` 的 `itable` 桩，打通 `Array<T>` 向 `List<T>` / `AnyRef` 向上转型、`is` / `as` / `as?` 类型判定及跨模块传递（含 `@Align(N)` 高对齐 `struct` 元素测试）。
- [x] **`listOf` / `vararg` 底层切换与 `for` 循环下标降级**：
  - 将 `vararg` 调用点封装与 `listOf(...)` / `emptyList()` 切换为直接构建紧凑 `Array<T>`。
  - 在前端/降级期将 `Array<T>` 与 `ArrayList<T>` 上的 `for (x in ...)`（含 `break`、`continue`、`defer` 与循环变量捕获每轮独立绑定）降级为下标循环。

## 三期：`Slice<T>` / `MutableSlice<T>`、`@External` 零拷贝缓冲、`Array<UByte>` 底座与集合升级

- [x] **`Slice<T>` 与 `MutableSlice<T>` 及安全视图打通**：
  - 在 `std` 实现 16 字节 `Slice<T>` 与 `MutableSlice<T>`（子切片、下标访问与值类型元素原地写回、值类型迭代器、`for` 下标循环降级、`*slice` 变长参数展开、`toArray()`、`toList()`、`copyInto`、常用高阶 `inline` 扩展及内容 `==` / `hashCode` / `toString`）。
  - 为 `Array<T>` 提供 `.asSlice()` / `.slice(...)` / `.asMutableSlice()` / `.mutableSlice(...)`；为 `ArrayList<T>` 提供 `toArray()`，并在前端受控支持零值合法元素 `ArrayList<T>` 的 `.asSlice()` / `.asMutableSlice()`（非零值合法元素编译期拒绝并补负面单测）。
- [x] **`@External` 的 `@Pointer` / `@MutablePointer` 连续缓冲零拷贝直传**：
  - 在前端校验、LIR、`c11_emitter` 与 `ykrt_vm` 外部调用桩中打通外部兼容纯值元素 `T` 的 `Array<T>(?)`、`Slice<T>(?)`（仅 `@Pointer`）、`MutableSlice<T>(?)` 原地传递 `data + offset * stride` 首地址（`null` 传 `NULL`）。
  - 在 `tests/ext_dll/` 与 `host_tests` / `yk_tests` 中补充整数组、带偏移子切片、`null` 可选缓冲、大对齐 `struct` 数组及 `YK_GC_STRESS=1` 下的 C 读写互操作回归测试。
- [x] **`Array<UByte>` 二进制/UTF-8 底座与集合体验全面拉齐**：
  - 实现 `String` 与 `Array<UByte>` / `Slice<UByte>` / `MutableSlice<UByte>` 的 UTF-8 编解码及大小端整数读写 API。
  - 统一补齐 `ArrayList`、`HashSet`、`HashMap` 的内容 `equals` / `hashCode` 与 `List.contentEquals`；补齐 `ArrayList` 常用方法（`MutableList(size) { ... }`、`addAll`、`removeLast`、`removeLastOrNull`、`fill`、`ensureCapacity`、`trimToSize`、`reverse`、`sort` 等）；以内部线性字节缓冲重写集合 `toString()` 与 `joinToString()`。

---

## 退出验收

- [x] 全仓源码、标准库、测试与文档已完成 `@Pointer` / `@MutablePointer` / `@WideString` / `@CString` 迁移，旧缩写属性不再被接受。
- [x] `zeroed<T>()`、`Array<T>(size)`、`InlineArray<T, N>()` 的正向零值用例与负面类型安全拦截单测全部通过；动态集合已彻底移除 `zeroSlot` 额外堆对象。
- [x] `Array<T>`（含值类型、`@Align(N)` 高对齐 `struct`、可空类型、带负载 `enum`、跨模块共享引用类型及 `List<T>` 多态分派）与 `Slice<T>` / `MutableSlice<T>` 在 `.ykb` 与文件/字节 `.ykn` 双模及 `YK_GC_STRESS=1` 下全部跑通；`ArrayList<String>` 等非零值合法列表获取底层零拷贝切片被编译期拒绝。
- [x] `@External` 通过 `@Pointer` / `@MutablePointer` 零拷贝传递 `Array<T>(?)`、`Slice<T>(?)`、`MutableSlice<T>(?)`（含非零 `offset` 子切片）在 x64 双模下读写一致，ARM64 `.ykn` 交叉编译通过。
- [x] `Array<UByte>` 与字节切片的 UTF-8 编解码、大小端整数读写、集合内容 `==` / 引用 `===`、`for` 下标降级、线性 `toString()` 及 VM 堆内嵌聚合原地读写全部通过回归，`xmake test-all` 与 `xmake format-check` 全绿。

## 施工笔记

- **双模字节码格式与核心隔离**：`.ykb` 协议次版本推进至 `15`（保留大版本兼容性拒绝旧/未知模式），新增堆偏移原型/下标原地读写、整型/浮点按位互转指令与 `@Pointer` / `@MutablePointer` 缓冲参数模式；`ykrt_core` 仅新增 UTF-8 校验/解码、`String` 含 `\0` 安全的按字节比较与 `Comparable<AnyRef>` `itable` 挂载，保持零 `ykrt_vm` 符号依赖。
- **编译器与标准库关键实现**：
  - 区分 `OperatorIndex` 读/写类型（`setterResultType`），修正 `HashMap<String, Int>` 等 `get` 返回 `V?` 而 `set` 接收 `V` 的索引赋值多余可空包装问题。
  - 将泛型扩展调用解析与导出函数体契约指纹升级为基于参数类型签名去重（`formatGenericFuncContractKey` + 重载匹配度择优），支持 `Slice` / `MutableSlice` / `Array` 的多类型 `contentEquals` / `copyInto` 重载与跨模块契约校验。
  - 在共享引用泛型约束检查中允许共享类型参数在函数体内将已绑定的规范 `Comparable<AnyRef>` 透传至内部 `_sortComparableRange<T>` 等辅助函数；`Float` / `Double` 四则/关系运算符严格保持 IEEE 754 语义，而 `compareTo` / `sort()` 采用 IEEE 全序，并由 `sortWith` 以 `inline` 迭代快排避免高阶函数签名擦除失配。
  - 标准库内部 `ByteStringBuilder` 将所有容器 `toString()` / `joinToString()` 收口为线性复杂度拼接，`Array<T>` 底层直挂 `RawArray` 与 `List<T>` 接口表，`Slice<T>` / `MutableSlice<T>` 保持 16 字节零堆分配布局并禁止 `ArrayList<非零值合法元素>` 取底层切片（含绑定/未绑定方法引用双路径拦截，`sortWith` 快排区间栈使用栈上 `InlineArray<Int, 64>()` 零堆分配）。
- **验收**：`xmake format-check` 全绿；`xmake test-all`（常规模式与 `YK_GC_STRESS=1` 下 `yk_tests` 69/69 单元 + 56/56 双模用例、`pure_aot_test`、`host_tests`）100% 通过；ARM64 `.ykn`（含 `std` 与第 3 期用例）交叉编译与 Clang `aarch64-pc-windows-msvc` 运行时语法警告检查全过。
