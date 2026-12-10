# 002 @External直接互操作与原生回调后置

> 本文已将[批次1的“8：原生互操作分层”](../batch1/8：原生互操作分层.md)第 2 点、[批次3的“4：原生模块映像与空间导入表”](../batch3/4：原生模块映像与空间导入表.md)第 7 点及[批次3的“6：模块装载接口与映像去CRT”](../batch3/6：模块装载接口与映像去CRT.md)中属性名 `@Extern` 更名为 `@External`；并将[批次1的“8：原生互操作分层”](../batch1/8：原生互操作分层.md)第 2 点中“M3 实现原生回调、解释器用预编译蹦床池（AOT 直接生成 C 函数）”的安排与做法废弃。

日期 2026-12-10。

## 背景

M3 要落地免 C++ 胶水直调 C / Win32 DLL 的能力。[LANG.md](../../LANG.md) 原先将属性暂名 `@Extern`，并留下了原生指针、结构体指针参数与宽字符串转码的具体语法待定。同时，复盘原生回调时发现两个问题：一是 [B3-4](../batch3/4：原生模块映像与空间导入表.md) 已废除线程局部空间指针，AOT 函数必须显式接收 `YkSpace*`，因此被 Win32 裸函数指针调回时 AOT 也无法靠“直接生成裸 C 函数”定位所属空间与闭包环境；二是 `EnumWindows` 同步回调与 `WndProc` 长期异步回调的生命周期差异需要显式的可关闭句柄，而 M3 尚无泛型与 `use`。

## 决定

1. **统一命名为 `@External`**：内置属性定名为 `@External("dll", name = "...")`（省略 `name` 时取 YaniKo 函数名），与 `@Native`、`internal` 的完整词风保持一致，且避免在 C/C++ 实现与公开 API 命名中撞上 `extern` 关键字。64 位 Windows（x64 / ARM64）下 `__cdecl` 与 `__stdcall` 二进制调用约定合一，不设调用约定参数。
2. **外部兼容纯值类型边界**：能跨过 `@External` 的类型仅限基础数值标量（`Byte`~`Long`、`UByte`~`ULong`、`NInt`、`NUInt`、`Float`、`Double`、`Boolean`、`Char`；返回类型另含 `Unit`），以及字段递归全为外部兼容类型的非空 `struct` 与 `InlineArray<T, N>`（遵循自然对齐与 `@Align(N)`）。任何含 GC 引用（`String`、`class`、闭包）、接口、可空值类型或 `enum` 的类型均在编译期拒绝过界。
3. **指针传递：不引入 `CPointer<T>`，采用 `NInt` + 参数 `@Ptr` / `@MutPtr`**：
   - 不透明句柄（`HWND`、`HANDLE`）与裸地址（`void*`）统一使用 `NInt` / `NUInt`（`0` 即 `NULL`）。
   - 调用期按指针传递外部兼容值类型使用参数内置属性：
     - `@Ptr`（对应 `const T*`）：可传任意值表达式；修饰可空参数 `@Ptr x: T?` 时，`null` 传 C 的 `NULL`，非空传栈上值地址，调用后不写回。
     - `@MutPtr`（对应 `T*`）：参数类型须非空，调用处须为可写左值，在原生栈上传递并在 C 返回后写回左值（不把 GC 对象内部字段地址直接暴露给外部 C）。
   - `InlineArray<T, N>` 仅经 `@Ptr` / `@MutPtr` 传首地址；按值传参或按值返回的外部兼容 `struct` 大小上限为 **16 字节**（超出时编译报错，改用 `@Ptr` / `@MutPtr`）。
4. **字符串转码：`@WStr` 与 `@CStr`，禁止裸 `String`**：
   - `@External` 参数或返回值禁止裸写不带属性的 `String` / `String?`。
   - 参数标 `@WStr`（`String` / `String?`）：`null` 传 `NULL`，非空在调用期转为以 `L'\0'` 结尾的临时 UTF-16LE 缓冲（短串走栈缓冲，长串走临时堆块），返回即释放。
   - 参数标 `@CStr`（`String` / `String?`）：`null` 传 `NULL`，非空直接传 `YkString` 末尾自带 `\0` 的 UTF-8 `const char*`（零拷贝）。
   - `ykrt` 在 `@External` 返回清理临时堆缓冲前后保存并恢复当前线程的 Win32 `LastError`，保证紧接调用 `GetLastError` 能拿到真实错误码。
5. **分层与原生回调后置**：
   - `.ykn` 的外部 DLL 解析与空间权限检查放在 `ykrt_core`；解释器的 x64 / ARM64 固定形状 C 调用桩放在 `ykrt_vm`。
   - 原生回调移出 M3，后置至 M6（待 M4 泛型与 `AutoCloseable` / `use` 就位后）：届时由 `ykrt_core` 提供双模共用的空间绑定蹦床槽（绑定 `(YkSpace*, YkClosure*)` 并登记 GC 根），在语言层暴露显式生命周期的回调句柄，统一覆盖同步与长期异步回调。

## 为什么不选别的

- **引入 Kotlin/Native 式的 `CPointer<T>` 类型**：M3 尚无泛型，需编译器特判；且一旦指针可作为普通值逃逸出栈帧就会产生悬垂野指针，或被迫引入繁琐的 `memScoped` 分配器。
- **允许裸 `String` 直接传给 `@External`**：外部 C 函数不识别 `YkString` 对象头，忘记标注编码极易把对象头当字符串指针传出导致崩溃或乱码。
- **在 M3 先做仅限同步或无空间绑定的残缺原生回调**：AOT 在无 TLS 空间指针下无法靠裸 C 函数定位 `YkSpace*`，且无泛型的临时回调写法在 M4 后仍需推翻。

## 代价

- M3 期间无法直接向 `EnumWindows`、`CreateWindowExW`（`WndProc`）等需要 C 函数指针回调的 API 传入 YaniKo 闭包（需到 M6 或暂经宿主 `@Native` 中转）。
- 超过 16 字节的 C 按值传参结构体无法直调（Win32 系统 API 极少按值传大结构体）。
