# M4ex3 任务清单：双层 FFI 闭环与 `std.ffi` 作用域内存固定（`memScope` 与裸指针读写）

承接 [ROADMAP.md](ROADMAP.md) 的 M4ex3、[语言规范](../LANG.md)、[架构地图](../ARCHITECTURE.md)、[M4ex2 任务清单](m4ex2.md) 及相关 ADR（重点：[B4-2](../adr/batch4/2：@External直接互操作与原生回调后置.md)、[B5-2](../adr/batch5/2：std独立模块、两层命名空间与Boxed改名.md)、[B6-3](../adr/batch6/3：一等Array与Slice切片、零值初始化及互操作属性全拼化.md)、[B6-4](../adr/batch6/4：双层FFI模型与std.ffi作用域内存固定.md)）。本期决策已写入 `docs/adr/batch6/4：双层FFI模型与std.ffi作用域内存固定.md`（与 M4ex、M4ex2、M5 共用 `batch6`）。

> **本期原则**：
> - **坚守双层分工，不引 `CPointer<T>`**：`@Pointer` / `@MutablePointer` / `@WideString` / `@CString` 原样保留不做任何退化；`std.ffi` 仅服务于结构体字段内嵌裸指针、原生返回裸字符串指针及外部映射裸地址读写，所有裸地址在语言层统一表示为既有的 `NInt`（`0` 为 `NULL`）。
> - **全托管于非移动 GC 堆，`panic` 零原生泄漏**：`memScope` 内产生的临时 UTF-16LE 缓冲与单值副本一律分配在当前 `YkSpace` 的非移动 GC 堆上并挂入 `MemScope` 保活列表（先登记保活、再取物理首地址），不调用裸 `malloc` / `HeapAlloc`，确保即使块内触发 `panic` 跳过 `defer` 也绝无原生内存泄漏。
> - **死守空间外部能力与 GC 引用隔离边界**：未开启 `yk_space_set_external_enabled(space, 1)` 的空间调用任何 `std.ffi` 物理地址/裸内存原语必须立即 `panic`；`pin` / `pinValue` 必须在编译期静态卡死外部兼容纯值类型（含拦截未约束泛型模板与绑定/未绑定方法引用）。
> - **双模同构与 `YK_GC_STRESS=1` 全绿**：解释器（`.ykb`）与 C11 AOT（`.ykn`）行为逐字一致，`ykrt_core` 维持零 `ykrt_vm` 符号引用。

---

## 已定口径

- **命名空间与导出契约**：
  - 新增 `std/src/Ffi.yk`，顶部声明 `namespace std.ffi`（按 [B5-2](../adr/batch5/2：std独立模块、两层命名空间与Boxed改名.md) 不被 `import std.*` 自动导入，用户须显式 `import std.ffi.*` 或按名导入）。
- **`MemScope` 与 `memScope` 语义口径**：
  - `public class MemScope` 不提供公开构造函数（仅提供 `@PublishedApi internal` 构造/工厂供 `public inline fun <R> memScope(block: MemScope.() -> R): R` 调用）。
  - `memScope` 实现骨架：创建 `scope`（入口即校验当前空间已开启外部能力，未开启立即 `panic("external interop is disabled in this space")`）-> `defer { scope._close() }` -> `return scope.block()`。`_close()` 清空内部保活列表并将 `closed` 置为 `true`；在 `closed == true` 的实例上调用任何公开方法统一 `panic("MemScope has already been closed")`。
  - `MemScope` 公开方法（当参数为 `null` 时一律返回 `0`）：
    - `public fun wideString(s: String?): NInt`：`s == null` 返回 `0`；非空时按 `s.length` UTF-8 字节序列完整转换为 UTF-16LE（保留字符串中间可能存在的 `\0` 码元，用于 Win32 双零结尾串），末尾追加 `0u`（`L'\0'`），承载于 GC 堆 `RawArray<UShort>`，先挂入 `scope` 保活列表再返回数据区首地址 `NInt`。
    - `public fun cString(s: String?): NInt`：`s == null` 返回 `0`；非空时先将 `s` 挂入 `scope` 保活列表，再直接返回 `YkString` 内部自带末尾 `\0` 的 UTF-8 首地址 `NInt`（零拷贝）。
    - `public fun <T> pin(array: Array<T>?): NInt`、`public fun <T> pin(slice: Slice<T>): NInt`、`public fun <T> pin(slice: MutableSlice<T>): NInt`：`array == null` 返回 `0`；非空数组或切片（含 `size == 0` 的空数组/空切片）先将底层 `Array<T>` 挂入 `scope` 保活列表，再返回 `(uintptr_t)((uint8_t*)arr + arr->data_offset + (size_t)offset * stride)` 对应的 `NInt`。
    - `public fun <T> pinValue(value: T): NInt`：分配单元素 `Array<T>`（`rawAllocArray<T>(1)` 并写入 `value`，天然复用 `YkRawArray` 对 `@Align(N)` 高对齐 `struct` 元素的 `data_offset` 对齐支持），挂入 `scope` 保活列表并返回其元素首地址 `NInt`。
- **编译器前端对 `MemScope.pin` / `pinValue` 的静态安全校验**：
  - 在 `TypeChecker` 中对 `std.ffi.MemScope` 的 `pin` 与 `pinValue` 强制校验元素/值类型 `T` 满足 `isExternalCompatibleValueType(T, /*allowInlineArray=*/true)`；不满足时报错（如 `Array<String>`、含引用的 `struct`、可空值类型、`enum`、闭包等）。
  - 同时封堵两条绕过路径：① 在泛型模板静态扫描中拦截以未包裹类型参数 `T` 调用 `pin` / `pinValue`；② 在未绑定方法引用（`MemScope::pin` / `MemScope::pinValue`）与绑定方法引用（`scope::pin` / `scope::pinValue`）双路径前置校验 `isExternalCompatibleValueType`（或直接禁止对泛型 `pin` / `pinValue` 创建擦除方法引用）。
- **原生裸指针字符串读取与字节块传输口径（`namespace std.ffi`）**：
  - 全部函数入口均先校验当前 `YkSpace` 已开启 `external_enabled`（未开启则 `panic("external interop is disabled in this space")`），且保持纯 C11 UTF-16LE / UTF-8 转换与 `memmove` 拷贝，不污染线程 Win32 `LastError`：
  - `public fun readCString(ptr: NInt): String?`：`ptr == 0` 返回 `null`；否则从 `const char*` 扫描至首个 `\0` 并经 `yk_string_new` 构建合法 UTF-8 `String`（非法字节序列替换为 `U+FFFD`）。
  - `public fun readCString(ptr: NInt, byteCount: Int): String`：`byteCount < 0` 时 `panic`；`byteCount == 0` 返回 `""`；`byteCount > 0 && ptr == 0` 时 `panic("null pointer in readCString")`；按精确 `byteCount` 字节构建 `String`（保留内嵌 `\0`，非法 UTF-8 替换为 `U+FFFD`）。
  - `public fun readWideString(ptr: NInt): String?`：`ptr == 0` 返回 `null`；否则从 `const uint16_t*` 按 2 字节读取（用 `memcpy` 防未对齐指针 UB）扫描至首个 `0x0000` 码元，解码 UTF-16LE（合法代理对合并为 4 字节 UTF-8 标量，孤立高/低代理项替换为 `U+FFFD` `EF BF BD`）构建 `String`。
  - `public fun readWideString(ptr: NInt, unitCount: Int): String`：`unitCount < 0` 时 `panic`；`unitCount == 0` 返回 `""`；`unitCount > 0 && ptr == 0` 时 `panic("null pointer in readWideString")`；按精确 `unitCount` 个 16 位码元解码 UTF-16LE（保留内嵌 `0x0000` 转为 `\0`，孤立代理项替换为 `U+FFFD`）。
  - `public fun readBytes(src: NInt, byteCount: Int): Array<UByte>`：`byteCount < 0` 时 `panic`；`byteCount == 0` 返回 `emptyArray<UByte>()`；`byteCount > 0 && src == 0` 时 `panic("null pointer in readBytes")`；分配 `Array<UByte>(byteCount)` 并拷贝返回。
  - `public fun readBytes(src: NInt, dst: MutableSlice<UByte>)` 与 `public fun readBytes(src: NInt, dst: Array<UByte>)`：`dst.size == 0` 时无操作返回；`dst.size > 0 && src == 0` 时 `panic("null pointer in readBytes")`；按 `memmove` 拷入 `dst` 窗口。
  - `public fun writeBytes(dst: NInt, src: Slice<UByte>)`、`public fun writeBytes(dst: NInt, src: MutableSlice<UByte>)`、`public fun writeBytes(dst: NInt, src: Array<UByte>)`：`src.size == 0` 时无操作返回；`src.size > 0 && dst == 0` 时 `panic("null pointer in writeBytes")`；按 `memmove` 写出至 `dst`。

---

## 一期：运行时 `std.ffi` 原语、空间权限门控与前端 `pin` 类型安全校验

- [x] **`ykrt_core` 新增 `std.ffi` 内部 `@Native` 原语**：
  - 在 `ykrt/core/space.c` 注册仅供 `std` 使用的内部 `@Native` 函数（统一前置检查 `space->external_enabled`，未开启时 `yk_panic(space, "external interop is disabled in this space")`）：
    - 外部能力检查 / 字符串 UTF-8 内部首地址获取 / UTF-8 转 UTF-16LE `RawArray<UShort>` / `RawArray` 元素偏移地址计算（读取 `arr->data_offset` 与 `ykrt_obj_type_desc(&arr->header)->elem_stride`）；
    - 纯 C11 UTF-16LE（含未对齐安全读取、代理对与孤立代理项 `U+FFFD` 替换、内嵌 `\0` 保真）及 C 字符串转 `YkString*`；
    - 裸地址与 `RawArray<UByte>` 偏移区间的 `memmove` 双向读写。
- [x] **编译器前端 `MemScope.pin` / `pinValue` 静态类型安全加固**：
  - 在 `TypeChecker` 校验 `std.ffi.MemScope` 的 `pin` 与 `pinValue` 实参对应的元素/值类型 `T` 必须满足 `isExternalCompatibleValueType(T, true)`。
  - 在泛型模板静态检查与绑定/未绑定方法引用检查中封堵未约束泛型参数 `T` 及非法函数引用绕过路径，补齐 `test_frontend.cpp` 正向与负向单测。

## 二期：`std/src/Ffi.yk` 标准库封装、C 结构体嵌指针互操作与全量双模回归

- [x] **实现 `std/src/Ffi.yk`（`namespace std.ffi`）**：
  - 实现 `MemScope`（保活列表、`closed` 状态防逃逸、`wideString`、`cString`、`pin`、`pinValue`）与 `public inline fun <R> memScope(block: MemScope.() -> R): R`。
  - 实现 `readWideString`、`readCString`、`readBytes`、`writeBytes` 全部重载，确保 `xmake` 的 `std` 嵌入生成与 `yk_std_modules` 正常构建出更新后的 `std.ykb` 与 `std.ykn`。
- [x] **扩展 `tests/ext_dll/ext_test.c` 与全维度回归用例**：
  - 在 `ext_test.c` 新增接收“内嵌多个裸指针字段（含双零宽字符串 `const uint16_t*`、UTF-8 `const char*`、字节/整型切片指针、高对齐 `@Align(64)` 子结构体指针及输出缓冲区指针）”的测试 C 结构体与导出函数，以及返回静态/缓冲区 `const wchar_t*`（含孤立代理项与内嵌 `\0`）和 `const char*` 的测试导出函数。
  - 新增双模一致性用例（覆盖 `memScope` 多字段结构体传参、提前 `return` / `?` 退出、`YK_GC_STRESS=1` 下临时对象零悬垂、`readWideString` / `readCString` / `readBytes` / `writeBytes`）。
  - 在 `host_tests` / `test_runtime_vm.cpp` 中补充：① 未开启 `external_enabled` 的空间调用 `std.ffi` 触发预期 `panic`；② 逃逸 `MemScope` 在块外调用触发预期 `panic`；③ `memScope` 块内触发 `panic` 回卷后空间继续运行与多轮 GC 无崩溃、无泄漏。

---

## 退出验收

- [x] 未 `import std.ffi.*` 时根命名空间无 `memScope` / `MemScope` / `readCString` 等符号泄露；显式 `import std.ffi.*` 后单文件与多模块工程均可正常使用。
- [x] 前端对 `pin(arrayOf("str"))`、`pinValue("str")`、含引用 `struct`、未约束 `<T>` 泛型模板内 `pin` 及 `scope::pin` / `MemScope::pin` 非法方法引用全部准确报错。
- [x] 未开启 `external_enabled` 的空间调用 `memScope`、`readWideString`、`readCString`、`readBytes`、`writeBytes` 均触发 `"external interop is disabled in this space"`；块外调用已关闭 `MemScope` 触发 `"MemScope has already been closed"`。
- [x] 双模（`.ykb` 与文件/字节 `.ykn`）及 `YK_GC_STRESS=1` 下，C 结构体嵌裸指针（含双零宽串、`@Align(64)` 高对齐元素与子结构体）、原生字符串解码（含孤立代理项 `U+FFFD` 替换）与裸内存读写测试全部一致通过；ARM64 `.ykn` 交叉编译与 `ykrt_core` 零 `ykrt_vm` 符号检查通过，`xmake test-all` 与 `xmake format-check` 100% 全绿。

## 施工笔记

- **运行时安全门控与 Win32 隔离（`ykrt_core`）**：
  - 在 [ykrt/core/space.c](../../ykrt/core/space.c) 注册 11 个 `yk.ffi.*` 内部原语（全以纯 C11 UTF-8 / UTF-16LE 与 `memmove` 实现，不调用 Win32 `MultiByteToWideChar` 以免污染 `LastError`），入口统一前置校验 `space->external_enabled`，未开启即调用 `yk_panic(space, "external interop is disabled in this space")`。
  - 对 `std` 内部纯叶子原生原语跳过 `space->native_depth` 递增，使 `YK_ERR_PANIC` 可直接沿 VM/AOT 调用链完整回卷而不是按宿主重入触发强制中止；`ykrt_core` 维持零 `ykrt_vm` 符号引用。
- **编译器前端泛型方法、可见性与绕过封堵**：
  - 在 `ykc` 前端打通成员级泛型方法注册/实例化与方法引用解析（支持 `MemScope.pin<T>` / `pinValue<T>`），同时补齐 `AstSecondaryCtor` 的注解保留（支持 `@PublishedApi internal constructor()`）与跨模块 `@PublishedApi` / `internal` 成员可见性校验，并将 `memScope { ... }` 的自由泛型函数参数推断扩展至 Lambda 返回类型探测。
  - 在实参检查、未实例化泛型模板静态分析与绑定/未绑定方法引用三处统一执行 `isExternalCompatibleValueType(T, true)` 校验，封堵了通过未约束 `<T>` 模板与 `scope::pin` / `MemScope::pin` 绕过纯值约束的路径；一并修复了泛型调用检查期间 `m_funcSigs` 扩容导致的悬垂引用缺陷。
- **`std.ffi` 非移动 GC 保活设计**：
  - [std/src/Ffi.yk](../../std/src/Ffi.yk) 采用私有单向链表节点 `_FfiPinNode` 挂载保活对象，避免在未引用集合的用户模块中额外触发 `ArrayList` 泛型实例化；所有缓冲（UTF-16LE `Array<UShort>`、`pinValue` 单元素 `rawAllocArray<T>(1)` 与原数组）均先挂入保活链再取物理地址，`memScope` 通过 `defer { scope._close() }` 关闭并支持 `panic` 跨帧安全由 GC 回收。
- **验收**：`xmake format-check`（68 files）通过；`xmake` 与 `xmake test-all` 在常规模式与 `YK_GC_STRESS=1` 下全部通过（`yk_tests` 71/71 单元 + 57/57 双模用例、`pure_aot_test`、`host_tests`）；`yani build std --aot --target arm64` 与 `yani build tests\cases\interop\std_ffi_memscope.yk --aot --target arm64` 交叉编译通过，`ykrt_core` 零 `ykrt_vm` 符号检查通过。
