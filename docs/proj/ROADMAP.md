# 里程碑

> 实施原则：
>
> - 每个里程碑聚焦单一专项、按严格前后置依赖依次推进。
> - 凡进入主干的特性，解释器（VM）与转译 C（AOT）双后端必须同步跑通并通过一致性对比测试，禁止只做单边。
> - `yani` CLI 新增的任何命令与参数必须保持纯非交互式，方便自动化测试与 AI Agent 直接调用。
> - 语言特性以 [LANG.md](../LANG.md) 为准；里程碑只说“哪一期做”，不重复定义语义。
> - 一个里程碑可分为多期执行，期次在对应的 `m<N>.md` 中拆分。
> - 与验收无关的随手试验放在不进 Git 的临时目录。

## M0：设定确定与架构蓝图：已完成

目标：明确语言边界、双模同构架构、内存与错误处理模型、插件与依赖契约机制，建立项目文档基线。

范围：

- 建立 `docs/` 文档维护规范、`ARCHITECTURE.md` 系统地图与 `LANG.md` 语言规范。
- 完成 `batch1` 首批 10 篇核心架构决策记录（ADR）。
- 划定 M1 ~ M8 递进实施里程碑。

验收：

- `docs/` 下全部基线文档经主人拍板落盘。
- M0 关闭（M1 开启）时 `batch1` 封存，此后的新决策写入 `batch2`。

---

## M1：最小内核、双模管线与宿主原生函数：已完成

目标：打通从 `.yk` 源码到字节码解释执行与 C11 转译 MSVC 编译（x64/ARM64）的端到端主干，建立双模一致性自动化回归框架。

范围：

- CMake 工程骨架（`ykc`、`ykrt/core`、`ykrt/vm`、`cli`、`tests`）、`.clang-format` / `.clang-tidy`，以及非交互式 `yani run` / `yani run --aot` / `yani build` 基础命令。
- `yani.exe`：进程内编译源码并解释执行（`yani run`）；`yani run --aot` 把生成的 `.lib` 与最小宿主壳 `yani-host` 链接成临时测试程序运行。
- ykrt 拆为 core 与 vm 两部分（vm 向 core 注册，core 可单独链接）；空间 `YkSpace` 及 AOT 顶层状态经“当前空间”指针访问。
- 模块描述符与 `yk_register_module` 注册流程、`yk_` 符号编码规则。
- 基础类型（`Byte`~`Long`、`UByte`~`ULong`、`NInt`、`NUInt`、`Float`、`Double`、`Boolean`、`Char`）与 Kotlin 字面量规则、数值语义（回绕、饱和转换、除零 `panic`）与内建位运算中缀函数（`and`/`or`/`xor`/`shl`/`shr`/`ushr`/`inv()`）、不可变 `String`、定长数组 `InlineArray<T, N>`、值类型 `struct`（含方法与 `mutating fun`）。
- 函数定义与重载、局部变量（`val`/`var`）、表达式化 `if/else`、基础 `when`、`when (val x = ...)`、`while` / `do-while`、整数区间 `for`、带标签的 `break`/`continue`、语句级 `++`/`--`、`defer`。
- `panic`（含源码级调用栈打印与宿主调用入口回卷）。
- GC 骨架：对象头（含 `TypeId`）、统一分配接口、AOT 生成 Shadow Stack 维护代码、解释器根扫描回调；回收器暂不回收，空间销毁时整体释放（M2 换上真正的回收器）。`String` 从一开始就是正规 GC 对象。
- 字节码与 AOT 都携带源码行号信息（供 `panic` 调用栈，M8 调试器复用）；AOT 转译保证从左到右求值。
- 内置 `print` / `println`、基础类型转字符串（格式见 LANG.md）、`String` 按 `Char` 遍历与字符串模板。
- `@Native` 宿主注册原生函数（参数帧调用约定，见 [B1-8](../adr/batch1/8：原生互操作分层.md)）及 C++ 侧 `yk_bind` 辅助模板。

验收：

- 双模一致性测试套件全过（同一批 `.yk` 用例在 `yani run` 与 `yani run --aot` 下标准输出与退出码完全一致）。
- 测试宿主注册的原生函数（含标量、`struct` 参数与返回值）在双模下均被正确调用；故意触发的 `panic` 在双模下都能被宿主拦截并拿到调用栈。
- 只链接 ykrt-core 的纯 AOT 测试程序可运行；同一进程内两个空间各自的顶层变量互不干扰（`object` 单例属于 M2）。
- M1 关闭（M2 开启）时 `batch2` 封存，此后的新决策写入 `batch3`。

---

## M2：堆内存、Shadow Stack GC 与双模混跑：已完成

目标：补齐引用类型、空安全体系与自动内存回收，实现解释器与 AOT 机器码同进程双向闭包互调。

范围：

- `class`、`data class` / `data struct`（自动生成 `copy`/`componentN` 等）与解构声明、`AnyRef` 与所有类型的默认 `toString`/`hashCode`/`equals`、无父类型匿名对象与局部类型、`enum`（含带负载变体与 `when` 穷尽检查）、单例 `object`、`companion` 与对象表达式 `object : I { }`、次构造函数 `constructor`、`sealed interface` 与 `fun interface`（Lambda 转换）。
- 严格可空类型 `T?`（值类型内联标志位布局与引用类型空指针布局）及 `?.`、`?:`、`!!`、后缀 `?`（针对 `T?` 的提前返回）、`is` / `as` / `as?` 与智能转换（含局部 `var`）、`lateinit`。
- 函数类型、Lambda 表达式（含 `it`、参数解构、尾随 Lambda）与上下文变量捕获、`return@label`、统一 `YkClosure` 双向蹦床。
- 在 M1 的 GC 骨架上换上回收器：每个空间独立、空间内单线程、不移动对象的 Shadow Stack 精确标记-清除 GC，宿主显式触发接口、显式根 API 与原生 Finalizer 兜底。

验收：

- 构造含自引用与闭包相互捕获的压力测试，强制触发多轮 GC 后存活对象数据完整、不可达对象 100% 回收（无泄漏、无悬垂崩溃）。
- 提供“每次分配都触发完整回收”的 GC 压力模式（如 `YK_GC_STRESS=1` 与 `yk_space_set_gc_stress`），全套双模用例在此模式下全部跑通，确保 AOT Shadow Stack 临时槽、VM 寄存器及模块常量表根登记无遗漏。
- 深度递归测试用例只断言“足够深时触发 `panic` 且空间可续用”，不得依赖固定递归深度。
- C++ 测试宿主中预编译的 AOT 函数与运行时解释加载的 `.ykb` 字节码函数可互相传递并高频调用彼此创建的闭包。
- M2 关闭（M3 开启）时 `batch3` 封存，此后的新决策写入 `batch4`。

---

## M3：原生模块映像与 `@External` 直接调用 C/Win32：已完成

目标：AOT 产物改为运行时可从文件或字节装载的原生模块映像；不写 C++ 胶水即可从 YaniKo 直接调用系统或随附的外部 DLL 导出函数。

范围：

- 原生模块映像 `.ykn`（见 [B3-4](../adr/batch3/4：原生模块映像与空间导入表.md)、[B3-6](../adr/batch3/6：模块装载接口与映像去CRT.md)、[B4-1](../adr/batch4/1：空间外部能力、描述符魔数与模块装载模型.md)）：`link.exe` 产出无系统导入、无 CRT 初始化的 dll 格式映像，唯一导出 `yk_get_module_desc`（`YkModuleDesc` 首字段带魔数 `0x0D000721`），经运行时函数表调用 ykrt（`aot.h` 映像编译模式改写生成 C 的运行时调用；随 SDK 分发的 `ykimage_support.obj` 提供握手与 `memcpy` / `memset` 转发；`__chkstk` 从 `libcmt.lib` 静态链入；`fmod` 等数学函数经函数表；调试版产出 PDB）。
- 装载与空间接口：`runtime.h` 以 `yk_space_load_module`（从字节，按头区分 `0D 00 07 21` `.ykb` 与 PE `.ykn`）与 `yk_space_load_module_file`（从文件，`.ykn` 走系统 `LoadLibraryW`）取代 `yk_register_module` 与 `yk_space_load_bytecode`，移除旧 TLS 接口（`yk_current_space` / `yk_space_enter` / `yk_space_leave`），新增 `YK_ERR_DENIED`；ykrt-core 自带字节装载器（基址重定位、页属性、x64 / ARM64 展开表注册与装载期校验），同一映像进程内只映射一次。
- 工具链：移除静态 `.lib`；`yani build` 产出 `.ykn` 并去掉 `--crt`；`yani run --aot` 与 `yani-host` 直接经公开 `runtime.h` 装载映像。
- `@External` 声明与互操作（见 [B4-2](../adr/batch4/2：@External直接互操作与原生回调后置.md)）：AOT 经模块的外部函数槽调用（ykrt-core 装载模块时解析目标并填入），解释器由 ykrt-vm 以纯 C 固定形状函数指针调用（x64 / ARM64 各自的参数规则）。
- 支持外部兼容基础标量、`NInt` / `NUInt` 句柄与裸指针、`<= 16` 字节外部兼容 `struct` 按值传参/返回、`@Ptr`（只读指针，可空传 `NULL`）与 `@MutPtr`（可写左值指针写回）、`@WStr`（调用期临时 UTF-16LE 缓冲）与 `@CStr`（零拷贝 UTF-8 `const char*`）及返回路径 Win32 `LastError` 保护；`@Align(N)` 布局控制。
- 按空间控制外部能力：空间默认禁用 `@External`（禁用时含 `@External` 的模块拒绝装载并返回 `YK_ERR_DENIED`，宿主经 `yk_space_set_external_enabled` 显式开启），支持按空间添加外部 DLL 搜索目录（`yk_space_add_external_search_dir`，走 `LoadLibraryExW` 目录隔离加载）。

验收：

- 同一 `.ykn` 从文件与从字节装载行为一致，全部双模用例通过；`panic` 回卷可穿过自装载的代码；多个空间共用同一映像且各自状态隔离；只链 `ykrt_core` 的纯 AOT 测试与 M2 的 AOT ↔ VM 闭包混跑测试（`host_tests`）改为装载映像后继续通过；启用 ACG 的测试进程中从字节装载返回 `YK_ERR_DENIED`、从文件装载正常；ARM64 映像交叉产出通过（实机验证待设备）。
- 双模下通过 `@External` 调用 `user32` / `kernel32` 与空间自定义目录下的外部测试 C DLL（覆盖标量、`<= 16` 字节 `struct` 按值、`@Ptr` / `@MutPtr`、`@WStr` / `@CStr`、`@Align` 及 `GetLastError` 错误码保持）结果一致；默认未开启 `@External` 的空间拒绝装载含 `@External` 的模块。
- M3 关闭（M4 开启）时 `batch4` 封存，此后的新决策写入 `batch5`。

---

## M4：Kotlin 核心语法糖、真泛型与错误处理：已完成

目标：完整解锁面向复杂 DSL 的静态类型表达力与核心标准库。

范围：

- 具名参数、默认参数、`vararg` 与展开 `*`、用户 `infix fun` 与标准库 `until`/`downTo`/`step`/`to`、带接收器的函数类型（`Scope.() -> T`）。
- 顶层与类/接口内部成员扩展函数、扩展属性（支持双接收器作用域解析）；`annotation class` 声明与内置 `@DslMarker`。
- `inline` / `noinline` / `crossinline` 与内联 Lambda 的非局部返回、`@PublishedApi`；`interface`（含默认方法）、类委托（`by`）、属性委托（`by`）、运算符重载（白名单见 LANG.md）。
- 真泛型（值类型实参特化、引用类型实参共享，需要运行时 T 时自动特化，见 [B3-5](../adr/batch3/5：泛型值类型特化与引用类型共享.md)、[B4-3](../adr/batch4/3：Nothing可空不落地与双宇宙约束归属.md)；前置为把虚分派改为编译期槽位下标与接口方法表；支持接口约束与 `AnyRef` / `AnyValue` 约束、`Boxed`、`toAny()` 及构造器/带负载枚举变体函数引用 `::Type`）与独立标准库模块 `std`（见 [B5-2](../adr/batch5/2：std独立模块、两层命名空间与Boxed改名.md)，根 `namespace std` 自动导入、子命名空间显式导入，内部以仅 `std` 可见的连续 GC 数组原语承载集合）：`Result<T, E>`（与 `T?` 共用 `?.` / `?:` / `!!` / 后缀 `?`）、`Pair`、Kotlin 式集合（`List` / `MutableList` / `ArrayList`、`Map` / `MutableMap` / `HashMap`、`Set` / `MutableSet` / `HashSet`，以及 `listOf` / `mutableListOf` / `mapOf` 等；因 `T?? == T?` 扁平化，`Map` 额外提供 `tryGet(k): Result<V, Unit>` 以区分“键不存在”与“键存在但值为 `null`”）、迭代器协议（`listOf` / `mapOf` / `setOf` / `mutableMapOf` 等按插入顺序遍历，`HashMap` / `HashSet` 顺序不保证）、区间步进、作用域函数（`let` / `apply` / `also` / `run` / `with` / `takeIf` / `repeat`）、`use { }`、`lazy`；并由标准库泛型 `<T> fun print(x: T)` / `println(x: T)` 替代编译器前端 `TypeChecker::checkBuiltinPrint` 的按名字特判。
- 基于 `yani.yaml`（严格 YAML 1.2 子集）的多文件模块（依赖仅分默认私有与 `api: true` 公开透出，私有依赖对 `public` 签名 / `public inline` / `public` 泛型 / `@PublishedApi` 严格隔离，产物不合并打入依赖模块，见 [B5-1](../adr/batch5/1：yani.yaml模块清单与依赖隔离边界.md)）、`namespace` / `import`、可见性检查与本地源码依赖联合编译；宿主按依赖拓扑序（含率先装载 `std`）立马装载初始化，跨模块经按空间导入表链接（导入方生成同签名转接函数、导出方提供原生入口与参数帧封包、装载时校验契约指纹），AOT 与字节码模块可任意互相依赖（见 [B3-4](../adr/batch3/4：原生模块映像与空间导入表.md)、[B4-1](../adr/batch4/1：空间外部能力、描述符魔数与模块装载模型.md)）。

验收：

- 用纯 YaniKo 代码编写一套模拟声明式作用域嵌套（含双接收器成员扩展、`@DslMarker` 隔离、属性委托、`Result` 链式 `?.` 与 `?` 传播、值类型泛型 `MutableList<Vec2>` 原地修改、内联 `forEach` 中的非局部返回）的综合测试集，双模编译运行全过。
- 多模块工程中 AOT 模块与字节码模块互相依赖、双向调用，结果在双模下一致；契约指纹不匹配的模块被拒绝装载并报出原因。
- M4 关闭（M4ex 开启）时 `batch5` 封存，此后的新决策写入 `batch6`。

---

## M4ex：构建系统、AOT 工具链轻量化与清单解耦（xmake + Clang/LLD + 多 YAML）：已完成

目标：将仓库构建系统从 CMake 一次性切换为 `xmake`，将用户侧 `yani build --aot` 后端从强依赖本机 MSVC / `libcmt.lib` 切换为轻量外部 Clang + `lld-link`，并确立进 Git 的 `yaniko.module.yaml` 与不进 Git 的 `yaniko.local.yaml` 本机配置解耦骨架，在完整保留 `.ykn` 零 CRT 约束、`@External` / `@Native` 与双模混跑的前提下，减轻开发与分发负担（详见 [m4ex.md](m4ex.md)）。

范围：

- 开发侧构建转轨：以 `xmake.lua` 完整替代 `CMakeLists.txt`、`CMakePresets.json` 与 `cmake/` 脚本（含 `ykrt_core` 零 `ykrt_vm` 符号检查、`std` 源码嵌入生成、`format-check` 与测试入口），不搞长期双轨。
- 模块清单与本机环境解耦（见 [B6-2](../adr/batch6/2：模块清单拆为几个yaniko.xxx.yaml.md)）：将模块清单统一更名为 `yaniko.module.yaml`（不留旧名兼容别名），新增仅由 CLI 向上父目录查找读取、不进 Git 的 `yaniko.local.yaml`（首期仅含 `llvm_dir`，`ykc` 内核完全不感知）。
- 用户侧 AOT 后端转轨（见 [B6-1](../adr/batch6/1：构建系统与AOT工具链转轨xmake与Clang-LLD.md)）：`yani.exe` 保持轻量不内置编译器，执行 `--aot` 时按“命令行显式参数/环境变量 -> 最近祖先 `yaniko.local.yaml` 的 `llvm_dir` -> 相邻 `toolchain/` 目录（供安装包可选捆绑）-> 系统 `PATH`”四级探测外部 `clang` + `lld-link`（Windows-MSVC target，显式路径缺失工具时直接报错不静默回退），生成 C11 仅依赖 Clang 内置 freestanding 头与 `aot.h`，彻底脱离 Visual Studio Build Tools 与 Windows SDK。
- 零 `libcmt.lib` 支持：在 `ykimage_support` 中补齐 Clang 兼容分支（`-fno-builtin` 防 `memcpy`/`memset` 自递归）与轻量 x64 / ARM64 `__chkstk` 汇编，保持 `.pdata` 展开表、`panic` 栈回卷与零系统导入约束不变。
- 文档同步：已立 [B6-1](../adr/batch6/1：构建系统与AOT工具链转轨xmake与Clang-LLD.md) 与 [B6-2](../adr/batch6/2：模块清单拆为几个yaniko.xxx.yaml.md)，完成转轨后同步更新 [LANG.md](../LANG.md) 与 [ARCHITECTURE.md](../ARCHITECTURE.md)。

验收：

- 仅用 `xmake` 全量构建通过，旧 CMake 文件彻底移除；`ykrt_core` 零 `ykrt_vm` 符号检查在 LLVM 工具链下生效。
- 模块清单统一迁至 `yaniko.module.yaml`，`yaniko.local.yaml` 向上查找、未知键拦截与四级工具链定位（含显式路径 Fail-Fast）单测通过。
- `yani build --aot` 在无 VS / 无 Windows SDK / 无 `libcmt.lib` 的纯 Clang/LLD 环境下正常产出 `.ykn`，全套测试（`yk_tests`、`pure_aot_test`、`host_tests`，含 `@External`、`@Align`、ACG、跨模块混跑与新增 `>16KB` 局部大栈帧 `__chkstk` / `panic` 回卷用例）在常规模式与 `YK_GC_STRESS=1` 下全绿。
- x64 主机无需 ARM64 VS 组件即可直接交叉产出 ARM64 `.ykn`。

---

## M4ex2：一等定长数组 `Array<T>`、零拷贝切片 `Slice<T>`、零值初始化与互操作属性全拼化：已完成

目标：厘清栈/内联布局原语 `InlineArray<T, N>`、堆上运行期定长数组 `Array<T>` 与动态扩容 `ArrayList<T>` 的职责边界，补齐零堆分配切片 `Slice<T>` / `MutableSlice<T>`、静态零值初始化 `zeroed<T>()`、`Array<UByte>` 二进制/UTF-8 底座及 `@External` 连续缓冲零拷贝直传，并将互操作内置属性统一为 Kotlin 风格全拼命名（详见 [m4ex2.md](m4ex2.md)、[B6-3](../adr/batch6/3：一等Array与Slice切片、零值初始化及互操作属性全拼化.md)）。

范围：

- 互操作属性全拼化：将 `@Ptr`、`@MutPtr`、`@WStr`、`@CStr` 一次性更名为 `@Pointer`、`@MutablePointer`、`@WideString`、`@CString`（不留旧缩写别名）。
- 静态零值初始化与内部清零原语：实现零值合法类型判定（数值、`Boolean`、`Char`、`Unit`、`T?`、以及满足无 `init` / 无默认初值 / 字段全可见且递归零值合法的 `struct` 与 `InlineArray`），开放 `zeroed<T>()`、`Array<T>(size)`（`O(1)` 清零分配 + 纯零常量初始化 Lambda 折叠）与 `InlineArray<T, N>()`；在 `std` 内部补充 `rawArrayClear` 原语，移除 `ArrayList` / `HashSet` / `HashMap` 的 `zeroSlot` 额外堆对象。
- 一等 `Array<T>` 扶正与 `InlineArray` 原地读写优化：基于 `YkRawArray` 物理底座公开一等引用类型 `Array<T>`（final，`size >= 0`，1 次指针解引用，挂载 `base_vtable` 与只读 `List<T>` 的 `itable` 并支持 `a[i] = v`），将 `listOf(...)` 与 `vararg` 底层切换为紧凑 `Array<T>`；同时补齐 LIR 与 VM 对堆对象内嵌 `InlineArray` / `struct` 子元素的原地偏移读写，消除整块 `agg_stack` 往返拷贝。
- 值类型切片、`Array<UByte>` 二进制底座与 `@External` 零拷贝互操作：提供 16 字节 `struct` 切片 `Slice<T>`（只读）与 `MutableSlice<T>`（读写），支持对零值合法元素的 `ArrayList<T>` 取零拷贝切片视图，支持 `*slice` 变长展开；在 `String`、`Array<UByte>`、`Slice<UByte>` / `MutableSlice<UByte>` 上提供 UTF-8 编解码与大小端整数读写 API；开放外部兼容纯值元素 `T` 的 `Array<T>(?)`、`Slice<T>(?)`（仅 `@Pointer`）、`MutableSlice<T>(?)` 经 `@Pointer` / `@MutablePointer` 原地零拷贝传递堆内偏移首地址。
- 集合相等统一、遍历降级与常用方法补齐：统一 `Array`、`Slice`、`MutableSlice`、`ArrayList`、`HashSet`、`HashMap` 的 `==` / `hashCode` 按元素内容计算（对象身份用 `===` / `!==`，`List<T>` 补 `contentEquals`）；将 `Array`、`Slice`、`MutableSlice` 与 `ArrayList` 的 `for (x in ...)` 降级为下标循环；补齐 `ArrayList` 常用方法并消除 `toString()` / `joinToString()` 的 `O(n^2)` 拼接。

验收：

- 全仓代码与测试完成 `@Pointer` / `@MutablePointer` / `@WideString` / `@CString` 迁移，旧缩写属性名被编译器作为未知内置属性/未解析注解拦截。
- `zeroed<T>()`、`Array<T>(size)`、`InlineArray<T, N>()` 对零值合法类型（含嵌套 `struct` / `InlineArray` 与 `T?`）在双模下行为一致；对非空引用、`enum`、带 `init` 或含跨模块不可见字段的 `struct` 准确编译报错。
- `Array<T>`（值类型特化、高对齐 `@Align(N)` 元素、引用类型跨模块共享、向上转型为 `List<T>`、`is` / `as`、`vararg` / `listOf` 承载）与 `Slice<T>` / `MutableSlice<T>`（边界校验、内容 `==` / `===`、`Array<UByte>` UTF-8 及大小端整数读写）在双模与 `YK_GC_STRESS=1` 下全绿；非零值合法元素的 `ArrayList<String>` 无法获取底层零拷贝切片以严守空安全。
- 双模下通过 `@External` 向 Win32 / 测试 C DLL 以 `@Pointer` / `@MutablePointer` 传递 `Array<T>(?)`、`Slice<T>(?)`、`MutableSlice<T>(?)`（含非零 `offset` 子切片与 `null`）零拷贝读写结果一致，高压力 GC 下无悬垂或回收异常。
- VM 执行大尺寸堆对象内嵌 `InlineArray` 元素读写不再触发整块聚合往返拷贝，双模语义与求值顺序保持一致。

---

## M4ex3：双层 FFI 闭环与 `std.ffi` 作用域内存固定（`memScope` 与裸指针读写）：已完成

目标：在不引入 `CPointer<T>` / `.ptr` / `CVar` 且不改动 `@External` 参数属性快车道的前提下，于显式导入的 `namespace std.ffi` 中补齐基于非移动 GC 堆保活的 `memScope { ... }` 及原生裸指针字符串/字节读写辅助，彻底解决 Win32 / D3D11 结构体字段内嵌裸指针、原生函数返回裸字符串指针与映射裸地址读写痛点（详见 [m4ex3.md](m4ex3.md)、[B6-4](../adr/batch6/4：双层FFI模型与std.ffi作用域内存固定.md)）。

范围：

- 空间外部能力统一门控：`std.ffi` 底层运行时原语统一检查当前 `YkSpace` 的 `external_enabled`，未开启外部能力的空间调用时立即 `panic("external interop is disabled in this space")`，严防受限空间泄露堆地址或读写进程裸内存。
- 零原生泄漏的作用域固定器 `memScope { ... }`：提供 `MemScope` 及带接收器的 `inline fun <R> memScope(block: MemScope.() -> R): R`（退出时 `defer` 关闭并防逃逸误用），内置 `wideString(s: String?): NInt`（保留内嵌 `\0` 并补 `L'\0'`）、`cString(s: String?): NInt`（零拷贝保活）、`pin(arrayOrSlice): NInt` 与 `pinValue(v: T): NInt`（后两者静态要求 `T` 为外部兼容纯值类型，含未约束泛型模板与函数引用拦截）；临时缓冲全部承载于非移动 GC 堆，`panic` 回卷亦零原生内存泄漏。
- 原生裸指针字符串解码与字节块读写：在 `std.ffi` 提供 `readWideString(ptr)` / `readWideString(ptr, unitCount)`、`readCString(ptr)` / `readCString(ptr, byteCount)`（非法序列按规范替换为 `U+FFFD`），以及 `readBytes` / `writeBytes`（支持 `Array<UByte>`、`Slice<UByte>`、`MutableSlice<UByte>` 与 `NInt` 裸地址双向拷贝）。

验收：

- 未显式 `import std.ffi.*` 的普通模块名字空间不受污染；未启用 `external_enabled` 的 `YkSpace` 调用任一 `std.ffi` 原语均触发确定性 `panic` 并安全回卷。
- 前端准确拦截对非外部兼容类型（如 `Array<String>`、含引用的 `struct`、未约束泛型参数 `T` 及对应绑定/未绑定方法引用）调用 `MemScope.pin` / `pinValue`；逃逸 `MemScope` 实例在块外调用方法触发确定性 `panic`。
- 双模与 `YK_GC_STRESS=1` 下，通过 `memScope` 构造含多个裸指针字段（宽字符串含内嵌 `\0`、C 字符串、高对齐 `@Align(N)` 数组/子切片与嵌套子 `struct` 指针）的 C / Win32 结构体传给 `@External` 校验通过，且块内故意触发 `panic` 回卷后空间可无泄漏续用；`readWideString` / `readCString` / `readBytes` / `writeBytes` 双模结果逐字一致。

---

## M5pre：核心健壮性修缮与 Typed HIR 基础设施重整：已完成

先独立验收无插件编译路径，详见 [M5pre 清单](./m5pre.md)。M5pre 与 M5 的架构决策统一收录在 [batch7](../adr/batch7/)，取代 M4ex 系列归档中与 M5 共用批次的原计划。

- 修复 VM 资源清理、编译器诊断与 C ABI 异常边界、内联检查问题。建立编译、GC 与 VM 性能基线，按实测结果选择优化。
- 统一 HIR 遍历、构建与校验，拆分逻辑 HIR、泛型最终实例化、内联与模块契约定稿，预留空变换阶段。
- 验收要求包括缺陷回归、常规与 GC 压力下的完整测试、双模与混跑一致性、重构前后的性能对照。

---

## M5：Typed HIR 编译器插件系统与测试框架：已完成

M5pre 验收后，通过公开的 `include/yaniko/plugin.h` 允许外部仓库在构建时增强函数与类型。详见 [M5 清单与验收矩阵](./m5.md)。

- 通过 CLI 挂载 DLL 或宿主注册内存 Pass，精确校验 ABI 版本。插件按声明顺序串行改写逻辑 Typed HIR，每次改写后检查受影响范围。
- 支持直接变换实现签名、自动同步调用与模块契约。用上下文织入、相等性短路两个独立 DLL 验证组合、双模与跨模块行为，用非法插件验证诊断。
- 以独立 `test` 模块、测试发现插件与 `yani test` 验收实际使用。每个测试在双模下各独立调用一次，`panic` 仅使当次测试失败。

---

## M6：宿主嵌入 SDK、热替换与 `.yklib` 分发：验收未通过，整改中

目标：达到可被外部原生引擎（如独立仓库的 D3D11 UI 框架）生产级接入的交付标准。M6 前置及整改决策统一收录于 [batch8](../adr/batch8/)。完成[整改与复验](./m6.md#m6-整改与复验)并经复审通过后，方可关闭 M6、启动 M7。

范围：

- 引用泛型函数按需类型见证与依赖粒度细化（见 [B8-1](../adr/batch8/1：引用泛型函数按需类型见证与共享规则.md)、[B8-2](../adr/batch8/2：泛型依赖粒度、函数体契约与热替换兼容性.md)）：非 `inline` 泛型函数的引用类型参数按绑定后调用图按需追加内部 `TypeWitness`（签名契约编码逻辑类型参数槽与派生规则），保留具体实参语义检查与 [B7-8](../adr/batch7/8：共享证明与相等性依赖.md) 共享证明；拆分共享泛型调用与本地嵌入的特化、`inline`、默认参数及实际消费 `const val` 的跨模块依赖记录。
- 宿主嵌入 SDK、双向契约硬校验与 `@Native val`（见 [B8-3](../adr/batch8/3：宿主类型绑定、构造契约与C-C++双层SDK.md)、[B8-4](../adr/batch8/4：@Native顶层值注入与空间分阶段原子装载.md)、[B8-5](../adr/batch8/5：宿主引用句柄、原生资源所有权、数组与宿主闭包.md)）：
  - 稳定对外接口：`runtime.h`（纯 C11 空间管理与可选线程固定、模块三阶段装载与初始化前双向契约校验、装载失败逻辑回滚与退役模块延迟物理回收、强制带签名契约的 `@Native` 函数与 `@Native val` 装载期注入及同模块延迟构造计划、合法 `class` 构造与属性访问、`NativeHandle` 唯一释放权与 Finalizer、纯值 `Array<T>` 零拷贝访问、含引用复合值根保活、宿主 C/C++ 函数转 `YkClosure` 及无 Finalizer 冲突的捕获清理、`panic` 拦截与 `panic_hook`、空间间值拷贝）、`bind.h`（纯 C11 声明式绑定宏）、`bind.hpp`（C++20 强类型绑定 DSL、既有宿主 `struct` 直接映射、`yk::Ref<T>` / `yk::Rooted<T>`），以及 `compiler.h`（进程内内存源码编译）、`dev.h`；同步迁移历史无签名宿主测试。
- 原生回调互操作（见 [B4-2](../adr/batch4/2：@External直接互操作与原生回调后置.md)、[B8-6](../adr/batch8/6：双模原生回调、非拥有槽生命周期与线程边界.md)）：由 `ykrt-core` 提供默认 512 槽的静态短桩池 + x64 / ARM64 汇编统一入口 + C11 分发（零动态可执行代码，保持 ACG 兼容），在 `std.ffi` 提供单向拥有闭包的 `NativeCallback<F>` 及 `nativeCallback` / `tryNativeCallback` 双入口（非拥有槽关联配合 GC 内部专用孤儿槽注销打破引用环、默认绑定注册线程、活跃调用自关闭延迟归还、裸回调内未捕获 `panic` 直接终止进程），覆盖同步与长期异步 C/Win32 回调。
- `ykrt-vm` 字节码模块热替换机制与 `.ykb` 结构校验：暴露安全点接收新 `.ykb` 内存字节原子替换函数的接口，保留既有 GC 堆、普通顶层变量、已注入 `@Native val` 及 `object`/`companion` 单例状态与身份（仅对新增顶层项执行注入与初始化），使存量对象经接口与 `base_vtable`（`toString`/`equals`/`hashCode`）的动态分派、已存兼容闭包（含 `NativeCallback` 持有者）及经导入表调用它的 AOT 代码自动路由至新实现，不兼容旧 Lambda 保留旧实现及必要元数据直至回收；完备 `.ykb` 文件头版本号与加载期结构校验。
- `ykdev` 热更新编排：可选文件监视、后台调用 `ykc` 重编译、基于精确依赖形态的兼容性判定（重验共享泛型逻辑实例、联动重编嵌入旧特化/内联/默认参数/已消费 `const val` 的字节码下游，布局/分派描述符/契约破坏或 AOT 嵌入变化时拒绝并要求冷重启，规则见 [LANG.md](../LANG.md) §10）、`yk_dev_poll()` 安全点应用；`yani run --watch`。
- `.yklib` 预编译契约包打包（`yani pack`）与引用消费：封装模块公开/宿主契约、序列化泛型与内联 Typed HIR、`.ykb` 字节码及每目标架构 `.ykn` 模块映像，消费与装载时严格校验 ABI 版本与契约指纹。

验收：

- 引用泛型函数 `is T` / `as T` 跨模块深层调用链共享同一份定义方实现（含 `T?`、函数引用与插件隐藏参数组合），独立冷装载保持函数体契约防错绑校验。
- 纯 C11（`runtime.h` + `bind.h`）与 C++20（`bind.hpp`）双宿主测试（覆盖纯 AOT、VM 与混跑）：宿主既有 `struct` 零拷贝映射、`class` 合法构造与属性访问、同模块 `@Native val` 延迟构造与未就绪访问 `panic`、`NativeHandle` 显式关闭与 Finalizer 唯一释放权、纯值 `Array<T>` 零拷贝读写、含引用值根保活及宿主函数转 `YkClosure` 全过；字段偏移、可空性、可见性或签名不匹配在模块初始化前被明确拒绝并给出英文诊断。
- C++ 嵌入宿主与 `yani run --watch`：验证存量对象、单例、`@Native val`、回调及宿主入口在兼容替换后进入新版，覆盖共享泛型重验与嵌入依赖联动重编。不兼容时在初始化前拒绝；候选初始化失败时按 [LANG §10](../LANG.md) 验证模块回滚与业务副作用的边界。
- 第三方测试库打包为 `.yklib`（含泛型容器、`inline` 函数、经插件变换的声明与普通函数）后移走源码，下游工程引入该 `.yklib` 在解释模式与 AOT 模式下均能正常实例化泛型、内联并链接运行；ABI 版本或契约指纹不匹配的 `.yklib` / `.ykn`、损坏或大版本不匹配的 `.ykb` 被明确拒绝。
- `EnumWindows` 与长期窗口回调等 Win32 / C API 在解释执行与 `.ykn` AOT（含开启 ACG 的文件装载进程）下均正确回调至 YaniKo 闭包；可恢复 `panic` 跳过 `use` 后强制 GC 回收孤儿槽、捕获组件的引用环正常回收、执行中 GC/自关闭/嵌套重入无悬垂，跨线程非法回调被拦截。
- M6 关闭（M7 开启）时 `batch8` 封存，此后的新决策写入 `batch9`。

---

## M7：编辑器支持与轻量语言服务器（LSP）

目标：提供流畅的日常编码辅助体验。

范围：

- VS Code TextMate 语法高亮配置（`.yk`）。
- 复用 `ykc` 前端的容错解析与增量类型查询，实现 `yani lsp` 子命令（支持诊断波浪线、悬停类型提示、跳转定义、以及精确感知当前接收器 `this` 与成员扩展的自动补全；支持加载项目配置的编译器插件以识别插件变换后的函数调用合法性）。

验收：

- 无头 LSP 协议集成测试：针对未写完的残缺代码（如 `scope { Modifier.` 处），LSP 返回包含外层接收器成员扩展在内的准确补全列表，响应耗时低于 30ms。

---

## M8：调试器

目标：提供解释执行代码的源码级调试。

范围：

- ykrt-vm 提供断点与单步钩子；字节码行号表补充局部变量信息。
- ykdev 实现 DAP 调试协议（`yani dap`），支持按行断点、单步、调用栈与局部变量查看；调用栈可显示混跑中的 AOT 帧（AOT 代码本身仍用 Visual Studio 借 `#line` 调试，前提是映像从文件装载并带 PDB）。

验收：

- VS Code 通过 DAP 连接 `yani run` 与嵌入宿主，在 `.yk` 源码行上命中断点、单步并正确显示局部变量。

---

# 远期想法暂存中心（非正常里程碑内容，属于未来再说、仅供参考）

## 语言功能：语言级异步或协程支持

评估是在编译器中支持轻量无栈 `suspend` 状态机变换（或通过插件机制实现），还是在 `ykrt` 中集成基于 Windows Fiber 的有栈协程，简化复杂异步 IO 串行写法。

注：应避免把标准库分裂成同步/异步两套接口；常规后台耗时任务优先靠宿主线程、多空间投递或简单任务句柄轮询解决。

## 语言功能：原生 COM / C++ 虚表互操作语法糖

在 `@External` 基础上直接支持声明 `@ComInterface("IID-...")`，编译器自动按 `IUnknown` 虚表布局生成方法调用与引用计数包装，方便免 C++ 胶水直调 Win32 COM / DirectX / WebView2 接口。

## 体验增强：宿主壳 + 模块单文件分发

把用户的 `.ykn` 模块映像嵌入通用宿主壳 `yani-host` 的 exe 资源、启动时从字节装载，得到一个可直接分发的程序，用于不依赖外部引擎的小工具场景（产物仍是“宿主 + 模块”，非 YaniKo 直接产出 `.exe`）。

## 体验增强：`yani link` 统一值类型泛型实例

引用类型实参的规范实例已由定义方模块导出共享（见 [B3-5](../adr/batch3/5：泛型值类型特化与引用类型共享.md)、[B8-1](../adr/batch8/1：引用泛型函数按需类型见证与共享规则.md)），含值类型实参的实例仍由各使用方模块各生成一份。可在发布打包时由 `yani` 统一生成这些实例并去重，压缩发布体积。

## 体验增强：Workspace 管理

对于常见的 Monorepo 场景，有 Workspace 管理，能方便模块之间的建联（依赖关系管理），和免得多次/重复构建。

## 体验增强：`yani fmt` 代码格式化

按 LANG.md 码风自动格式化 `.yk` 源码。

## 语言功能：编译器自举

哪天标准库丰富且闲来无事时，用 YaniKo 重写一版编译器前端做终极压力验证（笑）。启动前需新立 ADR 废弃 [B1-4](../adr/batch1/4：编译器与运行时用C++开发且面向嵌入.md) 的“不自举”决定。

## 语言功能：空间间消息传递

在标准库中基于宿主 API 提供跨空间投递消息的设施（类似 Dart isolate / Web Worker），仍只传可深拷贝的值、不共享对象。是否要做、“可发送类型”如何约束，届时再定。

## 体验增强：系统级安装共享运行时

类似 .NET 的全局安装 ykrt。当前不支持（理由见 [B1-9](../adr/batch1/9：组件分层、空间与部署形态.md)），仅在出现大量独立 YaniKo 应用需要共用运行时时再评估。

## 语言功能：引用实参容器的双向跨界传递

元素为引用类型的 `Array<T>` 与以引用类型为实参的泛型实例在运行时共享描述符、不区分逻辑实参，M6 只允许它们由脚本流向宿主（见 [B8-7](../adr/batch8/7：宿主导出调用与闭包签名契约.md)）。若要让宿主把它们交回脚本，须为这类实例保留可核对的逻辑实参证据，会牵动泛型共享与 `TypeWitness` 的设计（[B3-5](../adr/batch3/5：泛型值类型特化与引用类型共享.md)、[B8-1](../adr/batch8/1：引用泛型函数按需类型见证与共享规则.md)），届时再评估成本。

## 体验增强：自动生成宿主 C/C++ 绑定声明或纯值头文件（`--emit-header`）

宿主互操作的核心契约校验与 C11 / C++20 声明式绑定 SDK 已在 [B8-3](../adr/batch8/3：宿主类型绑定、构造契约与C-C++双层SDK.md) 至 [B8-5](../adr/batch8/5：宿主引用句柄、原生资源所有权、数组与宿主闭包.md) 中定稿并纳入 M6。后续可在 `yani` CLI 提供可选的 `--emit-header` 工具，从模块公开契约自动导出 `bind.h` / `bind.hpp` 绑定样板或纯值 C11 结构体声明，减少大型宿主工程的手写绑定工作量。

## 语言功能：运行环境读取

提供可选的命令行参数、环境变量与工作目录读取（嵌入宿主模式下由空间决定是否开放或注入，不破沙箱边界）能力。

## 能力扩展：按需加装的扩展基本模块，目前阶段（未设计跨平台时）可基于 Win32 系统 DLL 包装实现

不往 `ykrt` 塞 C 代码、不引入 OpenSSL 等重型依赖，全部以纯 `.yk` 经 `@External` 薄包 Windows 系统 DLL，拆为按需显式引入的独立模块（不引入则零体积与权限开销；重型服务端、ORM、复杂正则等一律留给外部 C DLL + `.yklib`）：

- `fs`：薄包 `kernel32` 文件与目录接口，提供 `Path`、一次性读写与支持 `use { }` 的文件句柄（统一返回 `Result`），不做多层流套娃。
- `time`：仅提供 `QueryPerformanceCounter` 单调计时（`Instant` / `Duration`）与系统本地/UTC 时间格式化，不内置重型历史时区库。
- `process` / `random`：薄包 `CreateProcessW` 子进程管道执行，以及 `bcrypt.dll` 系统安全随机加纯 `.yk` 可设种子的轻量伪随机。
- `http`：薄包系统 `winhttp.dll`，零额外 DLL 复用系统证书库、TLS 与代理，覆盖常规接口调用与文件下载。

## 能力扩展：零反射 JSON 与编译期序列化插件

提供极简纯 `.yk` 的 JSON 读写器与 DOM，配合 M5 Typed HIR 编译器插件在编译期为 `data struct` / `data class` 自动生成静态序列化与反序列化代码，不引入运行时反射。

## 性能优化：LIR 临时寄存器合并与小常量复用

当前 LIR 到字节码保持 1:1 机械直译（见 [B2-1](../adr/batch2/1：降级LIR职责与定长字节码格式.md)），存在不少三地址临时寄存器的冗余 `MOV` 以及同一基本块内重复装载相同小常量（`CONST_IMM32`）。后续可在 LIR 层补充轻量拷贝折叠（Copy Coalescing）与基本块内常量复用 Pass，在不破坏双模语义一致性的前提下压减字节码指令数与寄存器槽数。
