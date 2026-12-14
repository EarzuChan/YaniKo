# 004 双层FFI模型与std.ffi作用域内存固定

日期 2026-12-14。

## 背景

[B4-2](../batch4/2：@External直接互操作与原生回调后置.md) 与 [B6-3](./3：一等Array与Slice切片、零值初始化及互操作属性全拼化.md) 确立了无 `CPointer<T>` 的 `@External` 函数参数属性体系（`@Pointer` / `@MutablePointer` / `@WideString` / `@CString`），覆盖了绝大多数日常 C / Win32 函数调用。但在编写实际 Win32 / D3D11 绑定时，仍存在三类函数参数属性无法覆盖的场景：① C 结构体字段内嵌裸指针（如 `WNDCLASSEXW.lpszClassName`、`STARTUPINFOW.lpTitle`、`D3D11_SUBRESOURCE_DATA.pSysMem` 及指向子描述符结构体的指针字段）；② 原生 API 返回或经结构体字段输出裸字符串指针（`const wchar_t*` / `const char*`）；③ 原生 API 映射出的裸内存地址读写（如 `ID3D11DeviceContext::Map`、`GlobalLock`）。若为此全面退回 Kotlin/Native 式的 `memScoped` + `CPointer<T>`，会让普通函数调用丧失强类型校验与单行调用体验；若完全不提供辅助，用户只能手工调用 `HeapAlloc` + `lstrcpyW` + `defer` 释放。需在不引入 `CPointer<T>` 的前提下补齐这套底层拼图。

## 决定

1. **确立双层外部互操作分工（保留声明式参数属性为主力，`std.ffi` 兜底裸地址场景）**：
    - **第一层（函数签名层，覆盖 95% 调用）**：保持 `@Pointer` / `@MutablePointer` / `@WideString` / `@CString` 不变，继续承担强类型检查、短宽串 C 栈缓冲零分配及值类型左值栈拷贝写回。
    - **第二层（显式作用域与裸地址辅助层，置于 `namespace std.ffi`）**：按 [B5-2](../batch5/2：std独立模块、两层命名空间与Boxed改名.md) 规则不自动导入，须显式 `import std.ffi.*`；后续 M6 的原生回调句柄亦统一归入 `std.ffi`。
2. **基于非移动 GC 堆保活的 `memScope { ... }`（`panic` 零原生内存泄漏）**：
    - 提供 `public inline fun <R> memScope(block: MemScope.() -> R): R`，内部通过 `defer` 在正常退出、非局部 `return`、`break` / `continue` 及 `?` 错误传播时确定性关闭作用域（置 `closed = true`，逃逸到块外再次调用 `MemScope` 方法时直接 `panic`）。
    - `MemScope` 仅开放四类返回 `NInt`（`null` 一律返回 `0`）的借用方法：
      - `wideString(s: String?): NInt`：按 `s.length` 字节长度转为末尾追加 `L'\0'` 的 UTF-16LE 缓冲（保留字符串内嵌 `\0`，支持 Win32 双零结尾串）；
      - `cString(s: String?): NInt`：零拷贝保活 `YkString` 并直接返回其末尾自带 `\0` 的内部 UTF-8 首地址；
      - `pin(buf: Array<T>?)` / `pin(slice: Slice<T>)` / `pin(slice: MutableSlice<T>): NInt`：编译期静态要求 `T` 为外部兼容纯值类型（同时拦截未约束泛型参数与非法函数引用），零拷贝保活底层数组并返回偏移首地址；
      - `pinValue(value: T): NInt`：编译期静态要求 `T` 为外部兼容纯值类型，以单元素 `Array<T>` 承载（天然满足 `@Align(N)` 高对齐）并保活返回首地址。
    - **全托管分配**：`wideString` 的 UTF-16LE 缓冲（`RawArray<UShort>`）与 `pinValue` 的单元素缓冲均直接分配在当前 `YkSpace` 的非移动 GC 堆上并挂入 `MemScope` 保活列表，先完成保活登记再取物理首地址。即使块内触发 `panic` 跳过 `defer`，栈帧回卷后保活列表随 `MemScope` 一并由 GC 或空间销毁完整回收，无需 `malloc` / `Finalizer`，绝无原生内存泄漏。
3. **补齐原生字符串读取与裸地址字节拷入拷出（`std.ffi`）**：
    - 字符串读取：`readWideString(ptr: NInt): String?`、`readWideString(ptr: NInt, unitCount: Int): String`（按 UTF-16LE 码元解码，孤立代理项替换为 `U+FFFD`），以及 `readCString(ptr: NInt): String?`、`readCString(ptr: NInt, byteCount: Int): String`（非法 UTF-8 替换为 `U+FFFD`）。
    - 字节块传输：`readBytes(src: NInt, byteCount: Int): Array<UByte>`、`readBytes(src: NInt, dst: MutableSlice<UByte>)`（及 `Array<UByte>` 重载）、`writeBytes(dst: NInt, src: Slice<UByte>)`（及 `Array<UByte>` / `MutableSlice<UByte>` 重载），底层按 `memmove` 语义拷贝并校验切片区间与非零长度下的空指针。
4. **严格绑定空间外部能力开关**：
    - `std.ffi` 全部涉及对象真实物理地址获取或原生裸指针解引用的运行时原语，入口统一检查 `YkSpace` 的 `external_enabled`；未开启外部能力的空间调用时立即 `panic("external interop is disabled in this space")`，防止受限插件空间泄露 ASLR 地址或任意读写进程内存。

## 为什么不选别的

- **废除 `@WideString` / `@Pointer` / `@MutablePointer`，全面退回 `memScope`**：会导致所有外部函数签名退化为无类型的 `NInt`，每次普通调用都要套 `memScope { ... }`，且丧失 `@MutablePointer` 后被迫引入 `CPointer<T>` / `CVar<T>` 才能取回 C 输出参数。
- **直接暴露无作用域的 `arr.address: NInt` 或 `str.toWidePtr(): NInt` 属性**：写成 `wc.lpszClassName = makeName().cStrAddr` 时临时对象在该表达式求值后即无 GC 根引用，下一条语句一旦触发 GC（尤其在 `YK_GC_STRESS=1` 下）立即产生悬垂指针。
- **`memScope` 底层使用 C `malloc` / `HeapAlloc` 配合 `defer` 释放**：语言规定 `panic` 回卷不执行 `defer`；若宿主捕获 `panic` 后继续复用该 `YkSpace`，原生堆块将永久泄漏。直接复用非移动 GC 堆既零泄漏又兼容高对齐。

## 代价

- 编译器前端需对 `std.ffi.MemScope` 的 `pin` / `pinValue` 补充与 `@Pointer` 一致的外部兼容纯值类型检查（含未约束泛型模板与函数引用拦截）。
- 用户若将 `memScope` 内取得的 `NInt` 整数缓存到作用域外部并在出块后交由原生代码解引用，运行时无法静态拦截（与向 `@External` 手工传入任意伪造 `NInt` 地址同属受信任原生互操作边界）。
