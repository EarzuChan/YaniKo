# 003 一等Array与Slice切片、零值初始化及互操作属性全拼化

> 本文已将[批次5的“2：std独立模块、两层命名空间与Boxed改名”](../batch5/2：std独立模块、两层命名空间与Boxed改名.md)第 3 点中“不向用户开放 `Array<T>`”的决定废弃；并将[批次4的“2：@External直接互操作与原生回调后置”](../batch4/2：@External直接互操作与原生回调后置.md)第 3、4 点中的参数内置属性名 `@Ptr` / `@MutPtr` / `@WStr` / `@CStr` 统一更名为 `@Pointer` / `@MutablePointer` / `@WideString` / `@CString`，同时扩展 `@Pointer` / `@MutablePointer` 支持堆连续数组与切片的零拷贝首地址传递。

日期 2026-12-14。

## 背景

[B5-2](../batch5/2：std独立模块、两层命名空间与Boxed改名.md) 未向用户公开运行期定长堆数组 `Array<T>`，导致定长连续数据只能退向栈/内联值类型 `InlineArray<T, N>`（长度须编译期固定，大缓冲按值拷贝重且易耗尽线程栈）或动态扩容的 `ArrayList<T>`（每次访问多一次间接指针解引用，且因可扩容与空余容量无法直接作为缓冲区传给 `@External`）。与此同时，运行时底层其实已具备按元素对齐平铺、支持精确条件 GC 扫描且不移动对象的 `YkRawArray`。此外，`std` 动态集合为擦除已删槽位的 GC 引用在每个实例上额外分配了 `zeroSlot` 堆对象，缺乏统一的零值初始化机制，集合内容相等（`==`）与遍历降级尚未拉齐，且 `@External` 参数属性 `@Ptr` / `@MutPtr` / `@WStr` / `@CStr` 的缩写风格与语言整体的 Kotlin 全拼命名不一致。趁 M5 开放插件生态与 M6 冻结 `.yklib` 契约前，通过 M4ex2 一次性理顺数组、切片、零值与互操作属性体系。

## 决定

1. **明确职责分工：内联布局原语 `InlineArray<T, N>` + 一等堆定长数组 `Array<T>` + 内部未初始化缓冲 `RawArray<T>`**：
    - **`InlineArray<T, N>`（值类型，`N >= 1`）**：收束为小尺寸固定内存布局原语（矩阵、向量、C 结构体定长内嵌字段），并补齐解释器对堆对象内嵌聚合子元素的原地偏移读写，消除整块 `agg_stack` 往返拷贝。
    - **`Array<T>`（公开一等引用类型，final，运行期定长 `size >= 0`）**：运行期直接映射 `YkRawArray*`（零外层包装对象、1 次指针解引用、值类型特化平铺、引用类型按 [B3-5](../batch3/5：泛型值类型特化与引用类型共享.md) 共享 `Array<AnyRef>`），实现只读 `List<T>` 接口（挂载 `base_vtable` 与 `List<T>` 的 `itable`）并额外提供下标写入 `a[i] = v`。不设 `ByteArray` / `IntArray` 等专用数组类或类型别名，二进制缓冲直接使用 `Array<UByte>` 并挂载 UTF-8 编解码与大小端整数读写扩展。`listOf(...)` 与 `vararg` 参数底层改由紧凑 `Array<T>` 承载（单次堆分配）。
    - **`RawArray<T>`（仅 `std` 内部可见）**：物理上同样映射 `YkRawArray*`，但允许未初始化空槽位与内部清零断根原语 `rawArrayClear(arr, index, count)`，专供 `ArrayList` / `HashMap` / `HashSet` 管理动态容量并移除全部 `zeroSlot` 额外堆对象，严禁将含未初始化或可被清零槽位的内部缓冲直接暴露为非空元素的公开 `Array<T>`。
2. **引入 16 字节值类型零拷贝窗口 `Slice<T>` 与 `MutableSlice<T>`**：
    - 均为三字段 `struct`（`backing: Array<T>`, `offset: Int`, `size: Int`），栈/寄存器传递零堆分配，`backing` 由 [B3-7](../batch3/7：可空值类型与带标签联合体精确GC扫描.md) 值类型精确 GC 自动扫描。
    - 拆分为只读 `Slice<T>`（无 `set`）与读写 `MutableSlice<T>`（带非 `mutating` 的 `operator fun set`，可经 `asSlice()` 转为 `Slice<T>`），弥补值类型 `val` 仅锁定自身字段而无法阻止改写引用成员元素的权限缺口。
    - `ArrayList<T>` 仅当 `T` 为零值合法类型时开放底层零拷贝切片视图，杜绝 `removeAt` 清零已删槽位后经旧切片读出非空引用类型 `NULL` 的空安全漏洞。
3. **静态“零值合法类型”判定与 `zeroed<T>()`**：
    - 零值合法类型定义为：基础数值、`Boolean`、`Char`、`Unit`、任意可空类型 `T?`、元素零值合法的 `InlineArray<T, N>`，以及所有存储字段递归零值合法、无 `init` 块、无字段默认初值表达式且存储字段对调用处全部可见的 `struct`（不含非空引用、`enum`、接口与函数类型）。
    - 对零值合法类型开放 `zeroed<T>()`、`Array<T>(size)`（直接复用清零分配，不跑初始化循环）与 `InlineArray<T, N>()`；并对 `Array(size) { 0 }` / `{ false }` / `{ null }` 等纯零常量初始化 Lambda 做清零折叠优化。
4. **集合内容相等统一与循环下标降级**：
    - `Array<T>`、`Slice<T>`、`MutableSlice<T>`、`ArrayList<T>`、`HashSet<T>`、`HashMap<K, V>` 的 `==` 与 `hashCode` 统一按元素内容计算；引用容器的对象身份比较统一使用 `===` / `!==`；`List<T>` 补充跨容器实现的 `contentEquals`。
    - 编译器在降级期将 `Array<T>`、`Slice<T>`、`MutableSlice<T>` 与 `ArrayList<T>` 上的 `for (x in ...)` 直接展开为下标循环，消除迭代器堆分配与接口虚调用。
5. **`@External` 参数属性全拼化与连续缓冲零拷贝直传**：
    - 内置参数属性一次性重命名为 `@Pointer`、`@MutablePointer`、`@WideString`、`@CString`，不保留旧缩写兼容别名。
    - 当 `T` 为外部兼容纯值类型时，`@Pointer` 支持 `Array<T>(?)` / `Slice<T>(?)`、`@MutablePointer` 支持 `Array<T>(?)` / `MutableSlice<T>(?)`：因 GC 不移动对象且调用期实参在当前帧 Shadow Stack 保活，直接原地传递堆内元素偏移首地址（`null` 传 `NULL`，零长数组/切片传非空对齐基址；不走栈拷贝写回，也不要求实参变量本身标为 `var`）。

## 为什么不选别的

- **用普通 `class Array<T>(private val raw: RawArray<T>)` 包装实现**：多一层堆对象头与指针跳转，退化为与 `ArrayList` 相同的两次解引用，失去一等定长数组的核心性能优势。
- **模仿 Kotlin 提供 `ByteArray` / `IntArray` 等八种原生数组或别名**：Kotlin 因泛型擦除导致 `Array<Byte>` 逐元素装箱才被迫拆出原生数组家族；YaniKo 值类型特化下 `Array<UByte>` 与 `Array<Int>` 本就零装箱连续平铺，且编译器已支持在具体泛型实参 `Array<UByte>` 上定义专属扩展，引入别名并无性能收益还会割裂类型习惯。
- **对任意 `T` 无条件开放 `default<T>()` 或 `ArrayList<T>.asSlice()`**：前者会把非空引用或带 `init` 不变量的类型填成非法 `NULL` / 全 0；后者在 `ArrayList.removeAt` 清零断根后会令既有 `Slice<String>` 读出 `NULL`，直接击穿严格空安全。
- **合并为单一 `Slice<T>` 靠 `val` / `var` 区分只读与可写**：`struct` 的 `val` 不可变性只到结构体自身字段为止，若 `Slice<T>` 提供写入方法，只读场景交出的 `val s: Slice<T>` 仍可被调用方篡改底层数组元素。

## 代价

- 编译器需为内建 `Array<T>` 的共享规范实例与各值类型特化实例合成 `base_vtable` 与 `List<T>` 的 `itable` 桩函数。
- 现有源码、测试与文档中的 `@Ptr` / `@MutPtr` / `@WStr` / `@CStr` 需一次性迁移至全拼属性名。
