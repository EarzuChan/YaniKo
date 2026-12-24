# M6 实施记录

> **历史快照：截至 `3ee44d0`。** 保留初版计划、验收条件、各批次实现及验证结果。旧 ABI、旧方案和各次“终验”不可当作当前结论。当前范围与进度见 [M6 任务书](../m6.md)，反例和裁决见 [复审记录](./reviews.md)。

按阶段查找：[初版计划](#实施原则与前后置依赖) · [原始验收矩阵](#m6-验收矩阵) · [实施笔记](#实施笔记) · [各批整改](#各批整改)。
按交付查找：[第二至六批](#终验与交付第二至第六批) · [第七批](#终验与交付第七批) · [第七批续修](#终验与交付第七批续修) · [第四轮独立复验](./reviews.md#独立复验范围)。

## 实施原则与前后置依赖

```mermaid
flowchart LR
    M61["M6.1 TypeWitness 与依赖细化"] --> M62["M6.2a~d 宿主 C11/C++20 SDK 与 @Native val"]
    M62 --> M63["M6.3 双模原生回调 NativeCallback"]
    M61 --> M64["M6.4 .ykb 校验、存量分派迁移与 VM 热替换"]
    M62 --> M64
    M63 --> M64
    M64 --> M65["M6.5 ykdev 热更新编排与 --watch"]
    M61 --> M66["M6.6 .yklib 无源码消费与全量验收"]
    M62 --> M66
    M63 --> M66
    M65 --> M66
```

1. **先定调用 ABI 与模块契约底座，再做热替换与 `.yklib` 归档**：
   - `TypeWitness`（M6.1）改变引用泛型函数的物理实现签名与跨模块实例归属；宿主双向契约表、`@Native val` 与合法构造/属性入口（M6.2）扩充 `.ykn` 的 `YkModuleDesc` 与 `.ykb` 契约段；`NativeCallback`（M6.3）向 `std.ffi` 与 `YkRuntimeApi` 增加运行时原语与 GC 内部清理钩子。
     三者须先于 VM 热替换（M6.4~M6.5）及 `.yklib` 格式定稿（M6.6）落地。
2. **二进制版本当期同步演进**：
   - 任何期次只要实际引入不兼容的二进制或协议变更（M6.1 ~ M6.3 均适用），**必须在当期同步递增** `YK_RUNTIME_ABI_VERSION` 和/或 `.ykb` 版本号并更新装载校验，禁止攒到 M6.4 才统一处理。鉴于项目尚未正式发布且旧字节码产物（`0.15` / `0.16`）不含宿主强契约元数据，允许在 M6 提升 `.ykb` 大版本号并移除旧兼容分支，明确拒绝无法满足新契约的旧产物；
     M6.4 负责在此基础上定型完备结构校验与同大版本向后兼容规则。
3. **自 M6.1 起预留无源码 `.yklib` 依赖边界**：
   - 现行 `yk_compile_linked` 仍依赖上游 `.yk` 源码文本逐字核对与内存 AST 借用。从 M6.1 起，凡涉及跨模块模板、`TypeWitness` 槽语义、`const val` 指纹及宿主公开契约的内部结构，均须解耦瞬态 AST 裸指针并明确可序列化数据边界，为 M6.6 真正移走上游源码消费 `.yklib` 铺平接口。
4. **死守组件隔离与纯 C11 边界**：
   - `ykrt_core` 保持纯 C11 且对 `ykrt_vm`、`ykc` 零符号依赖；`ykrt_vm` 对 `ykc` 零符号依赖；`include/yaniko/` 下公开 C11 头文件严禁泄露 C++ 类型或让 C++ 异常越界（`bind.hpp` 为叠加在 `runtime.h` 之上的纯头文件 C++20 封装）。
5. **双模同步与文档纪律**：
   - 除仅限字节码的安全点热替换外，所有特性在 VM（`.ykb`）、AOT 文件装载（`.ykn`）与 AOT 字节装载（`.ykn`）下行为一致，每期均须通过常规与 `YK_GC_STRESS=1` 双轮回归。[ARCHITECTURE.md](../../ARCHITECTURE.md) 仅在代码实际落地后同步更新，未实现前不提前写入冒充既有事实。

---

## M6.1　引用泛型函数 `TypeWitness` 与跨模块依赖粒度细化

前置：M5 基线。依据：[B8-1](../../adr/batch8/1：引用泛型函数按需类型见证与共享规则.md)、[B8-2](../../adr/batch8/2：泛型依赖粒度、函数体契约与热替换兼容性.md)。

- [x] **内部 `TypeWitness` 表示与运行时判定辅助**：
  - 在 `aot.h` / `ykrt_core` / `ykrt_vm` 补齐内部 `YkTypeWitness`（覆盖目标 `TypeId`、目标自身可空性与完整目标显示类型名，支持共享体内派生 `T?` 转发）及对应的 `is` / `as` / `as?` 判定入口，当期同步递增受影响的运行时/字节码版本。
- [x] **绑定后调用图见证需求传播、共享证明规范化与槽位契约编码**：
  - 将运行期类型需求分析从 AST 短名扫描迁移至重载决议、扩展绑定与插件变换后的实际调用关系不动点传播（含直接与互递归泛型调用）。
  - 在 `hir_sharing.cpp` 中将适合见证化的 `TypeCheck` / `TypeCast` 规范化为符号见证操作，避免因具体目标 `typeHash` 不同而误拒共享；保留调用点具体实参静态检查与重载绑定差异特化回退，泛型类自身类型参数维持既有策略。
  - 对齐 [B7-4](../../adr/batch7/4：逻辑签名、隐藏参数与直接签名变换.md) 插件隐藏参数的物理槽位顺序、函数引用创建期绑定与内部 Lambda 捕获；**在实现签名契约中精确编码每个隐藏见证槽对应的源逻辑类型参数位置及派生规则**（拦截 `<A, B>` 函数体从 `x is A` 变为 `x is B` 的语义错位）；
    同步迁移 `test_m5.cpp` 中依赖旧 `matches<T>` 不共享断言的 `m5_shared_function_ownership` 单测。
- [x] **跨模块可复用依赖形态拆分（含 `const val`）与无源码边界梳理**：
  - 重整 `instantiateGenericFunc` 与契约收集逻辑，明确区分“仅经导入表发起的共享泛型调用（记录逻辑实参集）”、“下游本地生成的特化实现（值特化及引用绑定差异特化）”与“下游已嵌入的展开体及编译期常量（`inline` 函数体、实际省略实参的默认参数表达式、以及实际消费的顶层/`object`/`companion` `const val`；未消费的 `const val` 不计入嵌入依赖）”。
  - 梳理跨模块契约与模板对 AST 的引用边界以适配后续无源码 `.yklib`；独立冷装载继续保留函数体与 `const val` 指纹硬校验，确保 M5 跨模块回归矩阵零退化。

---

## M6.2　宿主嵌入 SDK、双向契约硬校验与 `@Native val`

前置：M6.1。依据：[B8-3](../../adr/batch8/3：宿主类型绑定、构造契约与C-C++双层SDK.md)、[B8-4](../../adr/batch8/4：@Native顶层值注入与空间分阶段原子装载.md)、[B8-5](../../adr/batch8/5：宿主引用句柄、原生资源所有权、数组与宿主闭包.md)。本期体量大，内部按 4 个独立可验收子期推进：

### M6.2a　宿主类型契约元数据与强签名注册校验

- [x] 编译器为模块 `public` 自定义类型（`struct` / `enum` / `class` 的名义全名、字段名/类型/顺序/大小/偏移/对齐、嵌套与可空布局、枚举变体标签与负载、直接按值裸构造资格、公开构造器/属性/方法签名）及全部 `@Native fun` / `@Native val` 生成紧凑只读契约表（内部非公开类型不携带字段元数据），同步提升模块/字节码版本并清理不满足新契约的旧兼容分支。
- [x] `ykrt_core` 实现初始化前的宿主双向契约校验；无签名的内部原语注册仅限 `std` 白名单。错配或缺失时拒绝装载，提供精确到类型或成员的英文诊断。补齐宿主主动调用与闭包签名校验（R01、R03）。

### M6.2b　合法实例构造、公开属性访问、`@Native val` 与失败退役回滚

- [x] 导出并打通 `public class`（及不满足裸按值构造的 `public struct`）合法构造入口、公开属性读写与公开方法调用（完整执行主/次构造、初值、`init`、委托与分派描述符选择，遵守 `val`/`var` 与自定义访问器，严禁裸填 GC 对象）。
- [x] 前端与双后端支持顶层 `@Native("name") val`（拦截 `@Native var`、初始化器、`const`、`lateinit`、`by` 及非公开自定义绑定类型），实现宿主同模块类型的延迟构造计划。
- [x] 实现三阶段模块装载（① 全量静态契约与宿主绑定校验 -> ② 按文件路径字典序与声明序物化 `@Native val` -> ③ 执行普通顶层 `init_fn`）；**迁移 `typechecker_expr.cpp` 中仅针对直接顶层前向读取的旧编译期报错，统一改为直接与间接一致的顶层槽位就绪状态守卫与运行期确定性 `panic`**。
- [x] **统一 VM 与 AOT 的装载失败回滚生命周期**（R02、R07，见第二批整改记录）：阶段 1 失败直接释放本次资源；阶段 2 或 3 发生可回卷 `panic` 时立即撤销活跃模块，延迟回收仍被引用的描述符、代码与映像。逃逸对象或闭包后续访问失败模块的顶层变量、`@Native val` 或单例须确定性 `panic`。

### M6.2c　原生资源、纯值数组、复合值根与宿主闭包

- [x] 在 `std` 公开无公开构造器的不透明引用类型 `NativeHandle`，在 `runtime.h` 提供带原生类型标识核对的创建、`get`、`take` 与 `YkFinalizerFn` 共享唯一释放权 ABI（不依赖 `external_enabled`）。
- [x] 开放 `Array<UByte>` 与满足直接内存布局兼容的纯值 `Array<T>` 的宿主创建、长度查询与借用期零拷贝访问（严禁暴露含 GC 引用元素的可写裸内存）。
- [ ] 实现含嵌套 GC 引用复合值（`struct` / `enum`）的精确托管根保活、空间间值深拷贝（拒绝跨空间共享对象引用）及可选空间固定至指定 OS 线程接口（R08）。
- [x] 实现宿主 C 函数包装为标准 `YkClosure*`（不占用 `std.ffi` 静态蹦床池）；**妥善隔离捕获析构与 Finalizer 禁令**：纯原生无空间交互上下文可经 Finalizer 释放，涉及持有 YaniKo GC 引用（或含引用复合值）的捕获须走运行时可追踪环境槽或推迟至 GC 清扫 `in_finalizer` 结束后的安全点延迟清理队列执行，
  严防 `yk::Rooted<T>` 等在 Finalizer 内触发 `yk_root_remove` 违规 `panic` 或形成强根泄漏环。

### M6.2d　C11 `bind.h`、C++20 `bind.hpp` 便利 SDK 与宿主测试全面迁移

- [ ] 提供标准 C11 声明式绑定宏头 `include/yaniko/bind.h`（接入 `c_header_check` 纯 C11 编译检查）与 C++20 `include/yaniko/bind.hpp`（强类型绑定 DSL、既有 `struct` 映射、`yk::Ref<T>` / `yk::Rooted<T>`、带捕获可调用对象安全转 `YkClosure`），复验 R01、R03、R09、R13。
- [x] 将 `tests/host/` 与 `tests/pure_aot/` 全面迁移至新契约绑定 API 并补齐 `public` 标注，完成纯 C11 与 C++20 双宿主独立验收。

---

## M6.3　双模原生回调互操作（`ykrt-core` + `std.ffi`）

前置：M6.2。依据：[B8-6](../../adr/batch8/6：双模原生回调、非拥有槽生命周期与线程边界.md)。

- [x] **`ykrt-core` 静态短桩池与 x64 / ARM64 汇编统一入口**：
  - 实现默认进程级 512 槽的只读静态编号短桩表、x64 与 ARM64 汇编寄存器保存/恢复入口（遵守 16 字节栈对齐与展开表规范）及 C11 分发器，零动态可执行内存分配（保持 ACG 兼容），VM 与 AOT 共用。
  - 覆盖与 `@External` 对齐的按值外部兼容签名（标量、`NInt`/`NUInt`、`<= 16` 字节纯值 `struct`、x64 隐藏返回结构体指针、ARM64 HFA、整数/浮点混排、最多 24 参数栈溢出与 Win32 `LastError` 保护）。
- [x] **`std.ffi` 语言 API 与前端静态签名生成**：
  - 在 `std.ffi` 提供 `CallbackError`、`NativeCallback<F> : AutoCloseable`（`address`、`isClosed`、幂等 `close()`）、`nativeCallback(fn)` 与 `tryNativeCallback(fn)`，前置校验空间 `external_enabled`。
  - 前端静态拦截非法签名（可空、带接收器、含引用/非外部兼容类型、`>16` 字节按值 `struct`、未具体化泛型参数及未特化函数引用），并在类型明确处静态生成原生签名描述交给运行时。
- [x] **单向所有权、无环 GC 专用注销与线程/`panic` 边界**：
  - `NativeCallback` 强引用 `YkClosure`，蹦床槽与句柄保持非拥有关联；实现活跃调用栈上临时保活、`active_calls` 与 `CLOSING` 自关闭延迟归还、句柄不可达时 GC 清扫内部专用孤儿槽注销钩子，以及 `yk_space_destroy` 残留槽兜底清理。
  - 默认绑定注册线程（允许同线程重入，拦截跨线程回调闯入）；裸原生回调中未在更内层受保护宿主入口捕获的 `panic` 打印源码栈、调 `panic_hook` 后直接终止进程，保持宿主主动发起的 `yk_closure_call` 返回 `YK_ERR_PANIC` 语义不变。

---

## M6.4　`.ykb` 完备结构校验、存量对象分派迁移与 `ykrt-vm` 安全点热替换

前置：M6.1、M6.2、M6.3。依据：[LANG.md §10](../../LANG.md)、[ARCHITECTURE.md](../../ARCHITECTURE.md)、[B8-2](../../adr/batch8/2：泛型依赖粒度、函数体契约与热替换兼容性.md)、[B8-4](../../adr/batch8/4：@Native顶层值注入与空间分阶段原子装载.md)。

- [ ] **`.ykb` 版本策略定型与加载期完备结构校验**（R12）：
  - 定型 `.ykb` 头魔数 `0D 00 07 21` 与主/次版本号兼容规则（同大版本内向后兼容，大版本不同拒绝）。
  - 在 `ykb_loader.c` 补齐针对截断、越界节偏移、非法类型/常量/函数/寄存器索引、损坏契约表与未知操作码的完备结构校验，确保任意畸形字节流均安全返回 `YK_ERR_BAD_BYTECODE`。
- [ ] **`ykrt-vm` 安全点多模块原子热替换与存量对象动态分派迁移**（R01、R04、R05、R07、R11）：
  - 仅在目标空间安全点（调用栈无活跃 YaniKo 帧）接收一组新 `.ykb` 字节并原子应用。
  - 保留既有 GC 堆、普通顶层变量、已注入 `@Native val` 以及 `object` / `companion` 单例的初始化状态（含永久失败态）与实例身份；仅对新增项按三阶段规则执行注入与初始化。失败按 [LANG §10](../../LANG.md) 回滚本批模块及调用路由。
  - **存量对象动态分派与闭包同步迁移**：不仅更新模块函数表与跨模块空间导入表，还必须同步更新或间接路由兼容存量对象的类型动态分派目标（涵盖 `itable` 接口方法分派、`base_vtable` 的 `toString` / `equals` / `hashCode` 及 M5 泛型绑定分派描述符），使热替换前已创建的普通业务对象经接口或 `AnyRef` 调用时同样进入新实现；
    按“外层函数编码名 + 同签名出现序号 + 签名与捕获列表一致”迁移兼容 Lambda / 对象表达式，仅对不兼容的存活旧闭包/匿名对象保留退役代码与元数据直至 GC 回收。

---

## M6.5　`compiler.h` 定稿、`ykdev` 热更新编排与 `yani run --watch`

前置：M6.4。依据：[LANG.md §10](../../LANG.md)、[B8-2](../../adr/batch8/2：泛型依赖粒度、函数体契约与热替换兼容性.md)。

- [x] **`include/yaniko/compiler.h` 内存编译接口整理定稿**：
  - 稳定进程内单模块与多模块内存源码编译、插件挂载与结构化编译诊断读取 C11 接口，复核异常零越界与重复编译无泄漏。
- [ ] **`ykdev/` 与 `include/yaniko/dev.h` 热更新编排层**（R01、R06、R11）：
  - 实现开发会话管理：支持后台线程调用 `ykc` 重编译、可选内置文件监视与宿主外部文件变更通知投递。
  - 实现精确热替换兼容性判定器：
    - 核对类型布局与宿主绑定契约、类实现接口集、接口槽位顺序与签名、M5 分派描述符映射与相等性兼容键（`equality_key`）、被引用函数最终实现签名（含见证槽逻辑绑定）、顶层变量类型及新增 `@Native` 宿主绑定可用性；
    - 对共享泛型导入用 `ykc` 重新验证下游既有逻辑实参集的静态合法性、共享证明与调用契约；
    - 对实际嵌入了已变化 `inline` 体、默认参数表达式、**实际消费的 `const val`（顶层、`object`、`companion`）**或本地特化泛型实现（含值特化与引用绑定差异特化）的下游，自动将字节码下游纳入同批联动重编（未消费的 `const val` 变化直接放行）；若存在无法更新的 AOT 下游或任何无法证明安全迁移的情形，明确拒绝并报告冷重启原因。
  - 宿主主线程 `yk_dev_poll()` 在安全点原子提交替换结果并回调诊断通知。
- [x] **`yani run --watch` CLI 接入**：
  - 复用 `ykdev` 实现保存源码自动重编译与安全点热替换，提供可供自动化测试驱动的非阻塞退出/事件触发参数，遵守 CLI 非交互阻塞原则。

---

## M6.6　`.yklib` 无源码预编译契约包打包消费与全量交付验收

前置：M6.1、M6.2、M6.3、M6.5。依据：[B1-7](../../adr/batch1/7：模块契约与yklib依赖分发.md)、[B3-4](../../adr/batch3/4：原生模块映像与空间导入表.md)、[B7-5](../../adr/batch7/5：插件变换后的模块契约与函数体指纹.md)。

- [ ] **`.yklib` 格式、Typed HIR 序列化与 `yani pack`**（见 R10）：
  - 实现稳定的预编译契约包归档与展开前公开/可复用 Typed HIR 二进制序列化（涵盖插件变换后的最终公开契约、宿主校验元数据、`TypeWitness` 槽契约、`const val` 与默认参数/函数体指纹、所需外部 DLL、`.ykb` 字节码及 `yaniko.module.yaml` 指定目标架构的 `.ykn` 映像）。
  - 实现非交互式 `yani pack` 子命令与架构产物打包校验。
- [ ] **无源码 `.yklib` 依赖编译边界改造与消费校验**（R10、R12）：
  - 扩展 `compiler_api` / 前端模块输入边界，解除 `yk_compile_linked` 对上游 `.yk` 源码文本与内存 AST 的依赖：在物理移走上游 `.yk` 源码后，直接从 `.yklib` 反序列化契约与模板（不重复执行上游插件）完成泛型实例化、`TypeWitness` 传递、常量折叠与 `inline` 展开，并在解释、AOT 及混跑宿主中正常装载运行。
  - 严格拦截编译器/运行时 ABI 版本不匹配、目标架构缺失、损坏归档及契约指纹篡改的 `.yklib`。
- [ ] **全量回归、性能复核与文档同步**（整改后重跑）：
  - 运行完整验收矩阵（常规 + `YK_GC_STRESS=1`）、`xmake format-check`、`git diff --check`、`ykrt_core` 零 `ykrt_vm`/`ykc` 符号隔离检查及 `tests/bench.ps1` 性能对照；将已落地组件同步更新至 [ARCHITECTURE.md](../../ARCHITECTURE.md) 与 [README.md](../../../README.md)。

---

## M6 验收矩阵

### 专项：`TypeWitness` 与泛型共享

- 验收条件：跨模块多层引用泛型 `is T` / `!is T` / `as T` / `as? T`（含 `T = String?`、`T = ArrayList<String>`、互递归、函数引用、内部闭包捕获及与 M5 插件隐藏参数叠加）在定义方只生成一份共享实现（`m5_shared_function_ownership` 同步迁移通过），
  VM 与 AOT 输出及 `as` 失败文案逐字一致；**`<A, B>` 函数体由 `x is A` 改为 `x is B` 时签名契约哈希变化，未重编混装被准确拒绝**；存在重载绑定差异时仍正确特化

### 专项：纯 C11 与 C++20 双宿主绑定

- 验收条件：独立的纯 C11 宿主（`runtime.h` + `bind.h`）与 C++20 宿主（`bind.hpp`）在纯 AOT、VM、混跑下均跑通：既有宿主 C/C++ `struct` 零拷贝传参返回、带 `init`/私有限制 `struct` 拦截裸构造、`class` 经 SDK 合法构造与公开属性读写（含自定义访问器与 `val` 只读保护）；故意制造字段名/偏移/对齐/可空性/枚举变体/可见性/函数签名错配时，均在初始化前拒绝装载并返回清晰英文诊断

### 专项：`@Native val`、未初始化守卫与失败退役回滚

- 验收条件：同模块内定义 `public class` 并经宿主延迟构造计划注入 `@Native val`，后续普通顶层 `val` 正常读取且引用身份一致；
  直接或间接提前读取尚未物化的 `@Native val` 或尚未初始化的普通顶层变量（含循环依赖）在双模下统一触发运行期确定性 `panic`；**VM 与 AOT 双路径下，模块 B 装载中途创建对象/闭包并逃逸进已装载模块 A 后触发 `panic` 回滚：B 逻辑上未装载且可重新装载，强制多轮 GC 不发生描述符或代码 UAF，经逃逸对象/闭包访问 B 的顶层状态或单例触发确定性 `panic`**

### 专项：原生资源、数组与宿主闭包捕获

- 验收条件：`NativeHandle` 强类型包装在显式 `use`/`close` 与 GC / `yk_space_destroy` Finalizer 之间严格只释放一次，跨资源类型误取返回空并报错，且在禁用 `@External` 的空间内可用；纯值 `Array<UByte>` / `Array<Float>` 零拷贝读写正确；
  含嵌套引用 `struct`/`enum` 跨压力 GC 保活无悬垂；**宿主 C++ 闭包捕获 YaniKo 对象引用（含与对象互相引用成环）在压力 GC 回收与空间销毁时既不触发 `in_finalizer` 显式根违规 `panic` 也不泄漏**（且不占 `std.ffi` 回调槽）

### 专项：原生回调（ABI 与平台）

- 验收条件：双模及开启 ACG 的文件装载进程下，通过 `nativeCallback` / `tryNativeCallback` 调用 `EnumWindows` 等真实 Win32 API 与测试 C DLL（覆盖 x64 隐藏返回结构体指针、ARM64 HFA、整数/浮点混排、`>4`/`>8` 栈溢出参数、`<=16` 字节按值 `struct` 及 `LastError` 保持）结果一致；
  512 槽耗尽时 `tryNativeCallback` 返回 `Err`、`nativeCallback` 触发 `panic`；关闭 `@External` 的空间调用立即 `panic`

### 专项：原生回调（生命周期、GC 环与线程）

- 验收条件：① 可恢复 `panic` 跳过 `use` 后强制 GC 能 100% 回收孤儿蹦床槽；② 回调闭包捕获持有自身 `NativeCallback` 句柄的组件对象形成引用环，脱离外部根后强制 GC 完整回收整个环与槽位；③ 仍被脚本强引用的长期回调在 `YK_GC_STRESS=1` 下正常存活不误收；④ 回调执行中触发 GC、自调用 `close()`、多层同步嵌套重入均无悬垂或槽位抢占；⑤ 非注册线程触发回调被拦截；
  ⑥ 裸回调内触发未捕获 `panic` 打印源码栈、触发 `panic_hook` 后直接终止进程，而宿主 `yk_closure_call` 继续正常返回 `YK_ERR_PANIC`

### 专项：`.ykb` 校验、存量对象分派与 `ykdev` 热替换

- 验收条件：畸形/截断/越界/旧版不兼容 `.ykb` 全部安全返回 `YK_ERR_BAD_BYTECODE`；嵌入宿主通过 `dev.h` 建立**热替换前已存活的普通接口实现对象、`object`/`companion` 单例、`@Native val` 与 `NativeCallback`** 后修改源码热替换：① **存量对象经接口调用方法及 `toString`/`equals`/`hashCode` 动态分派均进入新实现，单例状态与身份不变**；
  ② 共享泛型重验通过（含存在 AOT 共享调用方）以及未消费 `const val` 变化时免重启直接替换；③ **被消费的跨模块 `const val`、`inline` 或特化实现变化时，字节码下游自动联动重编返回新值，存在 AOT 消费方时拒绝替换**；④ 改动类型布局、接口槽位/分派描述符或相等性兼容键时保守拒绝且既有状态无损；`yani run --watch` 自动热替换通过

### 专项：`.yklib` 无源码分发与消费

- 验收条件：含泛型容器、`TypeWitness` 泛型函数、`public inline`、默认参数、`const val`、插件织入声明及普通函数的库经 `yani pack` 打包并**物理删除上游 `.yk` 源码**后，下游模块在解释、AOT 及混跑模式下正常无源码编译、装载并运行；ABI 版本不匹配、缺架构或篡改契约指纹的 `.yklib` 被明确拒绝

---

## 实施笔记

### M6.1

- **二进制与 ABI 版本同步递增**：`YK_RUNTIME_ABI_VERSION` 由 `10` 升至 `11`（`include/yaniko/runtime.h`，同步更新 `aot.h` / `pe_loader.c` 的 `YkRuntimeApi` 表及 freestanding 头校验）；
  `.ykb` 字节码版本由 `0.16` 升至 `0.17`（`YK_YKB_FORMAT_MINOR = 17u`，并按实施原则 2 移除遗留 `0.15` 装载兼容分支）。
- **内部 `YkTypeWitness` 表示与零分配可空派生**：`YkTypeWitness` 为 24 字节纯值内部 ABI（`uint64_t target_type_id`、`const char* base_type_name`、`uint8_t allows_null` 及 7 字节对齐填充，0 GC 引用，前端内部类型 `$TypeWitness`，不暴露于 `runtime.h`）。
  `base_type_name` 始终保存剥离外层 `?` 后的非空完整目标显示名（如 `"String"`、`"ArrayList<String>"`），跨函数转发 `T -> T?` 时经 `yk_derive_nullable_witness` 仅置 `allows_null = 1`，零堆分配、零 GC 根开销，且当 `T = String?` 再派生 `T?` 或检查位点显式写 `x as T?` 失败时精确格式化为 `'String?'`，
  绝不产生 `'String??'`。
- **物理参数顺序与 M5 插件隐藏参数共存**：统一确立物理参数布局为 `[receiver (0..1)] -> [插件 $context 隐藏参数 (0..1)] -> [显式源码参数] -> [按源逻辑类型参数下标升序追加的 $witness_k 参数]`。
  该布局保持默认参数声明槽位索引不变，并在函数引用适配器（`::fn`、`Type::method`、`obj::method`）、嵌套闭包环境（`__witness_env_*`）及局部函数捕获提升中按值绑定见证，对外 `YkClosure` 调用签名零侵入。
- **绑定后需求传播、复合实参回退与 `sigHash` 槽位契约**：
  - `analyzeBoundGenericRuntimeDemands` 在重载决议、扩展绑定与插件 `LogicalProgram` 改写完成后按被检声明作用域（`m_collectDemandBindings`）收集调用图与类型实例化图并求最小不动点，覆盖直接调用、互递归、泛型方法、泛型函数引用与嵌套闭包。
  - 转发裸 `T` 与 `T?` 均通过 `TypeWitness` 共享同一实现；当 `f<T>` 将含 `T` 的复合泛型实参（如 `G<T>`）传给需要见证的被调类型参数，或在局部类体内捕获外层函数 `T` 做运行期判定时，按 [B8-1](../../adr/batch8/1：引用泛型函数按需类型见证与共享规则.md) 保守标记 `paramForceSpecialize` 回退为特化；
    泛型类 `class Box<T>` 自身类级类型参数保持特化，不扩张 `YkObjHeader`。
  - `hir_sharing.cpp` 将见证化 `TypeCheck` / `TypeCast` / `When`（`IsType` / `NotIsType`）规范化为符号见证证据，并在泛型实例化体内保留具体引用类对 `T` 的见证检查而不提前折叠为 `BoolLit`；保留调用点 `rawArgs` 的函数类型拦截、擦除泛型目标可推导性校验与静态不相容转换报错。
  - `computeFuncSigHash` 精确编码 `HirFunction::witnessSlots` 的 `(physicalParamIndex, logicalTypeParamIndex, derivationRule)`，`<A, B>` 由 `x is A` 改为 `x is B` 时导出 `sigHash` 必然改变，冷装载四向 `.ykb` / `.ykn` 未重编混装全部准确拒绝。
- **跨模块细粒度依赖分类与无源码边界（[B8-2](../../adr/batch8/2：泛型依赖粒度、函数体契约与热替换兼容性.md)）**：`HirModule` 与 `ModulePlan`（`compileResultPlan`）新增与 AST 裸指针解耦的三类可序列化依赖记录：① `sharedGenericCallDeps`（记录上游模块、模板键、共享导出符号键、逻辑类型实参列表、`sigHash` 与 `bodyHash`）；
  ② `specializedGenericDeps`（记录下游本地生成的值特化、引用绑定差异特化、复合见证回退特化及特化泛型类型）；③ `embeddedBodyDeps`（区分实际展开的 `InlineFunc`、实际省略实参的 `DefaultArg` 槽位，以及实际消费的顶层/`object`/`companion` `ConstVal`，未消费的 `const val` 不计入依赖）。
  独立冷装载产物（`.ykb` / `.ykn`）的 `importedBodyContracts` 继续输出函数体及已消费 `const val` 指纹，保证无 `ykc` 冷混装保守拒载。
- **回归与验收**：`xmake -j 2`、`xmake format-check`（93 文件）、`git diff --check` 与 `xmake test-all`（常规 + `YK_GC_STRESS=1` 双轮）全部通过：单元 `101/101`（含迁移后的 `m5_shared_function_ownership` / `m5_logical_invalidation` 及 `tests/unit/test_m6.cpp` 新增 5 组专项）、
  双模 `.yk` 用例 `61/61`（VM + AOT 文件/字节，含新增 3 组见证与转换文案用例）、M5 插件与跨模块矩阵（绑定 `331/331`、依赖 `744/744`）、`pure_aot_test` 与 `host_tests` 均零失败。

### M6.2a

- **二进制与 ABI 版本当期同步递增**：`YK_RUNTIME_ABI_VERSION` 由 `11` 升至 `12`，`YK_BYTECODE_MAJOR_VERSION` 由 `0` 升至 `1`（`.ykb` 版本号升为 `1.0`：`YK_YKB_FORMAT_MAJOR = YK_BYTECODE_MAJOR_VERSION`、`YK_YKB_FORMAT_MINOR = 0u`），明确拒绝不含宿主强契约段的旧 `.ykb`（`0.x`）
  与旧 `.ykn` 映像；同步更新 `aot.h`、`pe_loader.c`、`ykb_loader.c` 及 freestanding 纯 C11 头检查。
- **`@Native` 可见性静态门禁与规范类型签名（`ykc/`）**：
  - 非 `std` 内部原语的 `@Native` 签名（含直接传参/返回、`T?`、`Array<T>` 保留逻辑元素类型、`InlineArray<T, N>`、函数类型 `(P...) -> R` 及外层嵌套类型）凡引用非 `public` 自定义名义类型均在编译期报错；
    同时拦截带类型参数的泛型 `@Native` / `@External` 及同模块同名 `@Native` 签名冲突（`@Native` 声明本身仍允许 `private` / `internal`）。
  - `TypeTable::hostTypeSigOf` 统一生成编译器契约与宿主描述符共用的确定性规范签名（如 `"Int"`、`"String?"`、`"Array<meta_mod.PublicWidget>"`、`"InlineArray<Float,4>"`、`"(Fn(Int)->Boolean)?"`、`"host_mod.Point"`）。
- **只读公开类型契约与 `@Native` 需求表生成（`.ykn` & `.ykb`）**：
  - 仅对本模块 `public`（且全部外层类型 `public`）的非泛型 `struct` / `enum` / `class` / `interface` 输出 `YkTypeContractDesc`，`private` / `internal` 类型零导出；含非 `public` 存储字段的 `public struct` 仅置 `YK_HOST_TYPE_HAS_NON_PUBLIC_FIELDS` 并省略全部物理字段细节（零私有字段泄露）。
  - 精确计算 `YK_HOST_TYPE_POD_VALUE` 及各否决原因位（`HAS_GC_REFS`、`HAS_INIT_BLOCK`、`HAS_FIELD_DEFAULTS`、`HAS_NON_PUBLIC_FIELDS`、`HAS_NON_PUBLIC_CTOR`、`HAS_CUSTOM_ACCESSORS`、`HAS_NON_POD_FIELD`），
    并为 `public class` 的 `public` 存储属性预合成导出 getter/setter 符号键，连同 `public` 构造器与方法签名一并写入契约表，供 M6.2b 直接复用而无需再次变更二进制布局。
  - `.ykn` `YkModuleDesc::natives` 与 `.ykb` 原生表升级为完整 `YkNativeReqDesc`（`name`、`is_val`、`param_count`、`param_type_sigs`、`ret_type_sig`）。
- **纯 C11 强签名注册与初始化前双向校验（`runtime.h` & `ykrt_core`）**：
  - 移除 `runtime.h` 中无签名校验的 `yk_space_register_native` / `yk_space_resolve_native`；
    `yk_space_register_std_natives` 改走内部 `ykrt_space_register_internal_native` 并严格限制仅 `module_name == "std"` 可绑定（非 `std` 模块企图直接绑定 `"yk.*"` 原语一律在装载期以 `YK_ERR_BAD_MODULE` 拒绝）。
  - `runtime.h` 公开纯 C11 描述符 `YkHostTypeKind`、`YkHostFuncSig`、`YkHostFieldSpec`、`YkHostEnumVariantSpec`、`YkHostCtorSpec`、`YkHostPropSpec`、`YkHostMethodSpec`、`YkHostTypeSpec` 及深拷贝注册接口 `yk_space_bind_type` / `yk_space_bind_native`。
  - `ykrt_space_validate_and_bind_host_contracts` 在 `.ykn` 与 `.ykb` 模块 `init_fn` 运行前统一完成双向校验：核对宿主类型存在性与公开性、`POD_VALUE` 裸绑定资格与具体否决原因、`size`/`align`、字段名/顺序/类型/偏移、枚举变体名/`ordinal`/载荷布局、`class` 公开构造器/属性（含 `val` 与 `private set` 只读保护）/方法签名，
    以及 `@Native` 签名匹配与按值传递/返回的自定义 `struct`/`enum`（含嵌套结构体、值可空 `T?`、`InlineArray`）已注册匹配 `YkHostTypeSpec`；失配时在 `init_fn` 执行前干净返回 `YK_ERR_BAD_MODULE`（缺失 `@Native` 返回 `YK_ERR_NOT_FOUND`），零半装载残留。
- **`bind.hpp` 升级、既有测试迁移与专项验收**：
  - `include/yaniko/bind.hpp` 新增 `HostTypeTrait`、`Fn<R(Args...)>`、`NullableFn`、`Ref<Tag, Nullable>`、`ValueNullable<T>`、`bind_native`、`bind_raw_native`、`StructBinder`、`EnumBinder`、`ClassBinder`；
    同步迁移 `tests/pure_aot/`（纯 C11 栈上临时描述符深拷贝与失配拒载）、`tests/host/`、`test_frontend.cpp`、`test_multimodule.cpp`、`test_runtime_vm.cpp`。
  - 新增 `test_m6.cpp`（2 组编译期可见性/契约隐私、旧版字节码与 `std` 原语越权拦截测试）与 `host_tests.cpp`（3 种装载模式下 30+ 组双向契约失配与 `init_fn` 零执行断言）：`xmake -j 2`、`xmake format-check`（93 文件）、`git diff --check` 与 `xmake test-all`（常规 + `YK_GC_STRESS=1` 双轮，单元 `103/103`、
    用例 `61/61`、M5 插件、`pure_aot_test`、`host_tests`）全部通过。

### M6.2b

- **二进制与 ABI 版本同步递增**：`YK_RUNTIME_ABI_VERSION` 由 `12` 升至 `13`，`.ykb` 格式版本由 `1.0` 升至 `1.1`（`YK_YKB_FORMAT_MINOR = 1u`，新增 `YK_OP_GLOBAL_BEGIN_INIT` / `YK_OP_GLOBAL_FINISH_INIT` 操作码、顶层槽位元数据与契约隐藏 `$context` 标记）；
  同步更新 `aot.h`（`YkGlobalSlotDesc`、`YkModuleDesc::global_slots`、`YkRuntimeApi` 顶层就绪钩子）、`pe_loader.c`、`ykb_loader.c` 与 freestanding C11 头检查。
- **合法宿主实例构造、公开属性读写与公开方法调用（`runtime.h`、`ykc/`、`ykrt_core`、`ykrt_vm`）**：
  - 编译器为 `public class` 与 `public struct` 的全部 `public` 主/次构造器、`public` 属性（含 `public struct` 存储属性的导出 getter 与原地 `mutating` setter、自定义访问器、`by` 属性委托及 `lateinit` 检查）以及 `public` 非泛型方法（含类委托 `by` 转发方法、
    继承的同模块接口默认方法及 `public struct` 的 `mutating fun`）导出可调用入口，并精确记录 M5 编译期插件注入隐藏 `$context` 参数标记（宿主裸调时干净拦截报错，杜绝参数错位）。
  - `runtime.h` 新增纯 C11 接口 `yk_space_construct`、`yk_space_get_prop`、`yk_space_set_prop`、`yk_space_call_method`，统一在受保护 `YkUnwindEntry` 下执行（内部 `panic` 安全回卷返回 `YK_ERR_PANIC`）：`class` 接收器严格校验非空、本空间 GC 堆归属（`ykrt_gc_owns_object`）
    与 `yk_is_instance(obj, contract->type_id)`；`val` 与 `private set` 只读写入返回 `YK_ERR_DENIED`；`struct` 属性写入与 `mutating fun` 原地回写宿主值缓冲，VM（`.ykb`）、AOT（`.ykn` 文件/字节）及混跑语义完全一致。
- **顶层 `@Native("name") val` 与同模块延迟构造计划（[B8-4](../../adr/batch8/4：@Native顶层值注入与空间分阶段原子装载.md)）**：
  - 前端支持无初始化器的顶层 `@Native("name") val FOO: T`，编译期拦截 `@Native var`、非顶层位置（类/结构体/`object`/`companion`/接口/构造参数/扩展/局部）、带初始化器、`const`、`lateinit`、`by` 委托、泛型类型参数、缺失显式类型、非 `public` 自定义名义类型与重名冲突；
    输出 `YkNativeReqDesc`（`is_val = 1`）与按 `(规范化文件路径字典序, 文件内声明序)` 排列的顶层槽位描述符（顺带修复前端顶层变量显式泛型类型注解触发 `registerTypeMembers` 重复注册的既有缺陷）。
  - `runtime.h` 新增 `yk_space_provide_val`、`yk_space_provide_ref` 以及 `YkHostArg`（`YK_ARG_VALUE` / `YK_ARG_UTF8_STR` / `YK_ARG_REF` 及 freestanding 安全的 C11 内联构造辅助）+ `yk_space_provide_construct`；
    `gc_mark_all_roots` 完整扫描 `space->val_providers` 中全部直接对象引用、含引用值字节与构造实参引用，Stage ② 物化临时 `YkString*` 经影子帧固定，100% 抵御 `YK_GC_STRESS=1`。
- **三阶段确定性装载、统一顶层未就绪守卫与退役模块回滚（评审项 1 & 7a）**：
  - 移除 `typechecker_expr.cpp` 旧的仅限裸标识符直接前向读取编译期报错，补齐无类型顶层变量按需前向类型推导（拦截无显式类型循环推导），在 VM 与 AOT 双后端对每个非 `const` 顶层槽位统一维护 `UNINIT / INITIALIZING / READY / FAILED` 状态机（`lateinit var` 在 Stage ③ 到达声明点时转入 `READY`，此前读写触发未初始化顶层 `panic`，
    此后未赋值读取触发 `lateinit` `panic`）。
  - 模块装载严格按 Stage ①（依赖契约、宿主类型、`@Native fun`/`val` 及延迟构造签名全量静态校验，失败零副作用直接释放资源）-> Stage ②（按文件路径字典序与声明序物化全部 `@Native val`）-> Stage ③（按同样顺序执行普通顶层 `init_fn`）推进。
  - 阶段 ② 或 ③ 发生可恢复 `panic` 时撤销活跃模块，保留退役代码及描述符。原 AOT 文件测试用了两个不同路径，未覆盖同一路径重装后旧闭包访问新全局区的问题（R02）。
- **`bind.hpp` 过渡辅助与全量回归验收**：
  - `include/yaniko/bind.hpp` 新增 `HostArg`、`provide_val`、`provide_ref`、`provide_construct`、`provide_construct_args`、`construct`、`construct_into`、`get_prop`、`set_prop`、`call_method`、`call_method_void`。
  - 新增 `test_m6.cpp`（3 组编译期 `@Native val` 门禁、多文件逆序输入三阶段物化顺序与 9 类未就绪顶层读写 `panic`、插件隐藏 `$context` 宿主裸调拦截）、`host_tests.cpp`（三装载模式下类/非 POD 结构体构造、存储/委托/计算/`lateinit` 属性与 `mutating` 方法回写，
    以及 7 种同模/混跑 Stage ②/③ 逃逸对象与闭包回滚 GC 酷刑测试 + `DeleteFileW` `FreeLibrary` 校验）与纯 C11 `pure_aot_host.c` / `c_header_check.c` 覆盖：`xmake -j 2`、`xmake format-check`（93 文件）、`git diff --check` 与 `xmake test-all`（常规 + `YK_GC_STRESS=1` 双轮，
    单元 `106/106`、用例 `61/61`、M5 插件、`pure_aot_test`、`host_tests`）全部通过。

### M6.2c

- **二进制与 ABI 版本同步递增**：`YK_RUNTIME_ABI_VERSION` 由 `13` 升至 `14`，`.ykb` 格式版本由 `1.1` 升至 `1.2`（`YK_YKB_FORMAT_MINOR = 2u`，在 `YkTypeContractDesc` 新增 `value_gc_desc` / `array_type_desc`，
  并在 `YkModuleDesc` 与 `.ykb` 模块表新增 `YkValueArrayDesc` 纯值数组描述符索引）；同步更新 `aot.h`、`pe_loader.c`、`ykb_loader.c` 与 freestanding C11 头检查。
- **`std.NativeHandle` 一等引用类型与共享唯一释放权 ABI（[B8-5](../../adr/batch8/5：宿主引用句柄、原生资源所有权、数组与宿主闭包.md) 第 1~2 点）**：
  - 前端在根 `namespace std` 内置无公开构造器的不透明 `AnyRef` 子类型 `NativeHandle`（`hostTypeSigOf` = `"NativeHandle"`，`YK_NATIVE_HANDLE_TYPE_ID = 0x1D0D7DF0009F49D4ULL`），支持隐式 `import std.*`、`std.NativeHandle` 与 `import std.NativeHandle`，
    编译期拦截 `NativeHandle()`、`std.NativeHandle()` 与 `::NativeHandle`；
    完整贯通 `NativeHandle?`、`is`/`as`、`===`/`!==`、`==`/`!=`（身份相等）、确定性 `hashCode()`、`toString()`（`"NativeHandle@<hex>"`）与泛型容器共享，并补齐 `vm.c`（`is_ref_kind` / `vm_expected_ref_type_id` / `subtype_from_type_kind`）
    与 `gc_string.c` 对 `YK_TYPE_NATIVE_WRAPPER` 的一等引用支持，完全独立于 `space->external_enabled`。
  - `runtime.h` 公开 `YkNativeHandle`、`YkFinalizerFn` 及 `yk_native_handle_new`（要求 `space != NULL` 且 `type_tag != 0`）、`yk_native_handle_get`、`yk_native_handle_take`、`yk_native_handle_tag`：
    `take` 核对 `expected_type_tag` 成功后原子清空 `native_ptr = NULL` 与 `finalizer = NULL`，保证显式 `close()` 与后续 GC 清扫 / `yk_space_destroy` Finalizer 之间严格最多释放一次。
- **纯值 `Array<T>` 零拷贝访问与双模分派描述符解析（[B8-5](../../adr/batch8/5：宿主引用句柄、原生资源所有权、数组与宿主闭包.md) 第 3 点）**：
  - `std` 模块预实例化全部 14 种内置基础标量/布尔/字符的 `Array<T>` 并连同各模块实例化的纯值 `Array<T>` 一并导出至 `value_array_descs`（`YkTypeContractDesc` 亦携带对应自定义值类型的 `array_type_desc`）；`ykb_loader.c` 将纯值元素 `YK_TYPE_RAW_ARRAY` 的 `elem_desc` 归一为 `NULL` 以与 AOT 同构；
    宿主在模块装载前提前创建的纯值数组先挂载空间合成描述符，模块装载时由 `ykrt_space_upgrade_array_descs` 自动原地升级为带完整 `base_vtable` 与 `List<T>` `itable` 的模块描述符。
  - `runtime.h` 公开 `YkArray`、`yk_byte_array_new`、`yk_array_new_values`、`yk_array_len`、`yk_array_data_ro`、`yk_array_data_mut`，严格仅放行 14 种基础纯值类型及已绑定裸布局的 `POD_VALUE` `public struct` / 无载荷 `public enum`，对 `"String"`、`"AnyRef"`、`class`、闭包、
    `NativeHandle` 或含 GC 引用/非 POD 结构体一律拒绝。
- **复合值托管根（`YkValueRoot`）、跨空间深拷贝与可选空间线程固定（[B8-5](../../adr/batch8/5：宿主引用句柄、原生资源所有权、数组与宿主闭包.md) 第 3 点、[B8-6](../../adr/batch8/6：双模原生回调、非拥有槽生命周期与线程边界.md) 第 4 点）**：
  - `runtime.h` 公开 `YkValueRoot` 及 `yk_value_root_create` / `yk_value_root_get` / `yk_value_root_set` / `yk_value_root_destroy`，支持任意已装载复合值、`T?` 与 `InlineArray`，在 `gc_mark_all_roots` 中经精确 `YkTypeDesc`（`ykrt_gc_scan_value`）追踪内部全部嵌套 GC 引用，
    并在 `yk_space_destroy` 时自动兜底释放。
  - `yk_space_copy_value` 先静态核对双空间类型布局契约与递归可拷贝性，再以影子帧临时根保护目标空间中间分配，深度复制标量、`String`、纯值 `Array<T>` 及嵌套它们的 `public struct` / `public enum` / `T?` / `InlineArray`，确定性拒绝 `class`、`interface`、`AnyRef`、`YkClosure`、`NativeHandle` 跨空间共享。
  - 新增空间线程固定接口。原测试验证了非固定线程调用脚本与解绑被拒绝，未覆盖绑定、注入和能力开关等修改入口（R08）。
- **宿主函数转 `YkClosure*` 与清扫后延迟捕获清理（[B8-5](../../adr/batch8/5：宿主引用句柄、原生资源所有权、数组与宿主闭包.md) 第 4 点 & 评审项 4）**：
  - `runtime.h` 公开 `YkHostClosureFn`、`YkHostCleanupFn` 与 `yk_closure_from_host`：不占用任何 `std.ffi` 静态回调槽、纯 AOT 零 `ykrt_vm` 依赖；
    闭包 `env` 指向内部 GC 对象 `YK_TYPE_HOST_CLOSURE_ENV`，`captured_refs[0..N-1]` 作为直接 GC 边由 `gc_mark_object` 精确追踪（零 `explicit_roots` 强根，因此宿主闭包与持有该闭包的 YaniKo 对象互相引用成环后一旦脱离外部根即可被 mark-sweep GC 100% 成环回收）；调用期维护 `space->native_depth` 守卫边界。
  - GC 清扫回收 `YK_TYPE_HOST_CLOSURE_ENV` 时绝不在 `in_finalizer == 1` 期间直接调用 `cleanup(user_data)`，而是推入创建期已预留容量的 `pending_host_cleanups` 队列，待 Finalizer 清扫结束（`in_finalizer == 0`）后在 `in_host_cleanup == 1` 阶段统一执行（`yk_space_destroy` 亦在释放根表前统一排空）：
    该阶段继续禁止新 GC 分配、触发 GC 与重入空间执行，但允许 `yk_root_remove` 与 `yk_value_root_destroy` 正常注销而不触发 Finalizer 显式根违规 `panic`。
- **`bind.hpp` 扩展与全量回归验收**：
  - `include/yaniko/bind.hpp` 增补 `NullableNativeHandle`、`ArrayRef`、`native_type_tag`、`make_native_handle` / `get_native_handle` / `take_native_handle`、`Rooted<T>`、`ValueRoot<T>`、
    `make_value_array` / `array_span_ro` / `array_span_mut` 与 `make_host_closure<R(Args...)>`（自动拦截 C++ 异常转为 `yk_panic`）。
  - 新增 `test_m6.cpp`、`pure_aot_host.c`（纯 C11 独立验收）与 `host_tests.cpp`（VM / AOT 文件 / AOT 字节三模式下 `NativeHandle` 唯一释放权、纯值数组零拷贝与引用数组拒绝、`YkValueRoot` 压力 GC 保活、跨空间深拷贝与销毁源空间隔离、线程固定与解绑、
    宿主闭包与 YaniKo 对象双向引用环 GC 回收及 C++ `Rooted` 析构零 `in_finalizer` 冲突测试）：`xmake -j 2`、`xmake format-check`（93 文件）、`git diff --check` 与 `xmake test-all`（常规 + `YK_GC_STRESS=1` 双轮，单元 `107/107`、用例 `61/61`、M5 插件、`pure_aot_test`、`host_tests`）全部通过。

### M6.2d

- **纯标准 C11 声明式绑定头 `include/yaniko/bind.h`（[B8-3](../../adr/batch8/3：宿主类型绑定、构造契约与C-C++双层SDK.md) 第 1 点）**：
  - 100% 构建于 `include/yaniko/runtime.h` 之上，零 GNU 扩展、零空可变参数宏 UB，接入 `tests/c_header_check.c`（无 `aot.h` 独立编译）与 `tests/c_aot_header_check.c`（与 `aot.h` 共存零宏名冲突），通过严格 `-std=c11 -Wall -Wextra -Werror -Wpedantic -pedantic-errors` 检查。
  - 提供规范宿主类型签名常量与组合宏（`YK_SIG_UNIT`、`YK_SIG_BOOL`、`YK_SIG_I8`..`YK_SIG_U64`、`YK_SIG_NINT`/`NUINT`、`YK_SIG_FLOAT`/`DOUBLE`、`YK_SIG_CHAR`、`YK_SIG_STRING`、`YK_SIG_ANYREF`、`YK_SIG_NATIVE_HANDLE`、`YK_SIG_NULLABLE`、`YK_SIG_ARRAY`、
    `YK_SIG_INLINE_ARRAY`、`YK_SIG_FN`/`YK_SIG_NULLABLE_FN` 及值可空布局宏 `YK_DEFINE_VALUE_NULLABLE_TYPE`）。
  - 基于标准 C11 `_Generic`、`_Alignof(Type)`、`offsetof` 与复合字面量提供 `YK_FIELD`、`YK_FIELD_T`、`YK_FIELD_STRUCT`、`YK_FIELD_NAMED`、`YK_DEFINE_STRUCT`、`YK_DEFINE_PAYLOADLESS_ENUM`、
    `YK_DEFINE_ENUM`（含带载荷变体 `YK_ENUM_VARIANT_INL` / `YK_ENUM_PAYLOAD_FIELD`）、`YK_DEFINE_CLASS` / `YK_DEFINE_CLASS_EX` / `YK_DEFINE_INTERFACE`（`YK_CTORS` / `YK_PROPS` / `YK_METHODS`），以及 `YK_BIND_NATIVE_FN`/`FN0`、`YK_PROVIDE_VAL`、
    `YK_PROVIDE_CONSTRUCT`、`YK_CONSTRUCT`、`YK_CALL_METHOD`、`YK_HOST_CLOSURE`、`yk_bind_native_tag`、`YK_NATIVE_HANDLE_GET`/`TAKE`、`YK_ARRAY_DATA_RO`/`MUT` 等全套内联与宏辅助。
- **C++20 强类型绑定 DSL `include/yaniko/bind.hpp` 完善与升级（[B8-3](../../adr/batch8/3：宿主类型绑定、构造契约与C-C++双层SDK.md)、[B8-4](../../adr/batch8/4：@Native顶层值注入与空间分阶段原子装载.md)、[B8-5](../../adr/batch8/5：宿主引用句柄、原生资源所有权、数组与宿主闭包.md)）**：
  - 支持零侵入直接绑定宿主既有 C/C++ `struct` 与 `enum`：运行期流畅描述器 `yk::structure<Vector2>("ui.Vec2").field("x", &Vector2::x)...` / `yk::enumeration<E>("...")`（支持带载荷变体）
    与编译期 NTTP 契约 `yk::Struct<"...">`/ `yk::Enum<"...">` 自动登记 `HostTypeTrait<T>` 并无 UB 推导成员字节偏移，使既有引擎结构体无需添加 `yk_type_name` 或宏即可直接用于 `@Native` 参数/返回、属性读写、`Array<Vector2>` 与构造实参。
  - 新增 C++20 `FixedString` NTTP 编译期类契约 `yk::Class<"ui.WindowInfo", yk::Constructor<...>, yk::Property<...>, yk::Method<...>>` 与同模块延迟构造计划 `WindowInfo::construct(...)`（产出的 `ConstructPlan` 直接由 `space.provide(...)` 消费）。
  - 新增 `yk::Space`（RAII 拥有）与 `yk::SpaceRef`（非拥有视图）：统一封装 `.bind_type`、`.bind<&fn>` / `.bind(name, &fn)`（静态去重分派槽池，零动态代码生成、ACG 兼容）/ `.bind(name, statelessLambda)`、`.provide`、`.make<ClassT>` / `.try_make`、`.call<R>` / `.try_call`、
    `.closure<Sig>(callable, trackedRefs...)`、`.value_root`、`.array` / `.array_span_ro` / `.array_span_mut`、`.native_handle` / `.owned_native_handle` 与 `.copy_value_to`，所有 C11 回调边界（`YkNativeFn` / `YkHostClosureFn`）
    100% 拦截 C++ 异常转为 `yk_panic`。
  - 完善 `yk::Ref<T>`（调用期零根表开销借用引用，自动携带当前调用 `YkSpace*`，无需额外声明 `YkSpace*` 形参即可直接调用强类型/编译期校验 `.get_prop` / `.set_prop` / `.call`）与 `yk::Rooted<T>`（支持 `Rooted<WindowInfo>`、`Rooted<ClosureRef<Sig>>`、`Rooted<ArrayRef<T>>` 等拷贝/移动 RAII 显式根，
    可隐式转为 `yk::Ref<T>` 并共享同一套属性/方法/闭包调用接口）。
- **双宿主测试全面迁移与独立验收**：
  - 将 `tests/pure_aot/`（`pure_aot_mod.yk`、`pure_aot_host.c`）与 `tests/host/`（`host_mod.yk`、`host_init_panic.yk`、`host_tests.cpp`）全面迁移至新契约绑定 API 并补齐 `public` 标注，清理遗留 `yk_native_wrapper_new` 调用。
  - 新增独立纯 C11 双模宿主验收编译单元 `tests/host/c11_host_suite.c`（严格以 C11 编译、仅含 `runtime.h` + `bind.h`）与 `host_tests.cpp` 中的 C++20 `bind.hpp` 全特性验收套件，在 VM（`.ykb`）、AOT 文件（`.ykn`）、AOT 字节（`.ykn`）及双模混跑下完整验证结构体/枚举/类契约绑定、`@Native val` 同模块延迟构造、
    `NativeHandle`、`Array<T>` 零拷贝、`YkValueRoot`/`yk::ValueRoot`、跨空间深拷贝、有状态宿主闭包双向引用环 GC 回收及初始化前契约失配诊断：`xmake -j 2`、`xmake format-check`（96 文件）、`git diff --check` 与 `xmake test-all`（常规 + `YK_GC_STRESS=1` 双轮）全部通过。

### M6.3

- **二进制与 ABI 版本当期同步递增**：`YK_RUNTIME_ABI_VERSION` 由 `14` 升至 `15`（`include/yaniko/runtime.h`，在 `aot.h` / `pe_loader.c` 新增 `YK_TYPE_CALLBACK_HANDLE = 27`、`YkCallbackParamDesc`、`YkCallbackSigDesc` 与 `YkRuntimeApi::callback_alloc`），
  `.ykb` 格式版本由 `1.2` 升至 `1.3`（`YK_YKB_FORMAT_MINOR = 3u`，新增 `YK_OP_CALLBACK_ALLOC` 操作码与 `callback_sigs` 静态回调签名节）；同步更新 `tests/c_aot_header_check.c` 与 `tests/c_aot_image_header_check.c` 纯 C11 freestanding 校验。
- **`ykrt-core` 512 槽只读静态短桩池与 x64 / ARM64 汇编统一入口（`ykrt/core/callback_trampoline.c`）**：
  - 零 `ykrt_vm` 符号依赖、零动态可执行内存分配（无 `VirtualAlloc` RX/RWX，在开启 Windows ACG `ProcessDynamicCodePolicy` 的子进程中经 `LoadLibraryW` 文件装载 `.ykn` 直接驱动真实 Win32 `user32.dll` 回调验收通过）。
  - 预处理器宏在只读 `.text` 段展开 512 个静态编号短桩（`0..511`，将 `slot_id` 装入临时寄存器后跳转 `ykrt_cb_common_entry`）并在 `.rdata` 生成只读地址表：x64 汇编入口带完整 `.seh_proc` / `.seh_stackalloc` / `.seh_endprologue` 展开元数据、16 字节对齐栈与 32 字节 shadow space，保存 `RCX..R9`、
    `XMM0..XMM3` 与调用方栈参数基址；ARM64 汇编入口保存 `x29, x30`、`x0..x7`、`x8`、`d0..d7` 与栈参数基址，并通过 `clang-cl --target=aarch64-pc-windows-msvc /W4 /WX` 交叉编译与 ARM64 零导入 `.ykn` 构建验证。
  - C11 分发器 `ykrt_callback_dispatch` 与 `@External` 完全对称覆盖最多 24 参数：支持全部窄/宽有符号与无符号整数、`Boolean`（低字节归一）、`Char`、`NInt`/`NUInt`、`Float`/`Double`、x64 非 `{1, 2, 4, 8}` 字节 `<= 16B` 结构体的调用方指针解引用与 `RCX` 隐藏返回缓冲指针（`sret`，返回时回填 `RAX`）、
    ARM64 `float` x 1..4 / `double` x 1..2 HFA 与非 HFA `<= 16B` 双通用寄存器传参/返回，以及 `closure->entry` 返回后立即保存并在出口恢复 Win32 `GetLastError` / `SetLastError`；进程级池锁采用轻量 `SRWLOCK` 且绝不跨越 GC 分配或回调闭包执行体持锁。
- **`std.ffi` 语言 API 与调用点静态签名生成（`std/src/Ffi.yk`、`ykc/`、`ykrt_vm`）**：
  - `namespace std.ffi` 新增 `public enum CallbackError { PoolExhausted }`、无公开构造器的共享泛型类 `public class NativeCallback<F> : AutoCloseable`（`address: NInt`、`isClosed: Boolean`、幂等 `close()`，顺带补齐前端泛型类次构造器决议与跨模块构造拦截），
    以及强制按具体 `F` 特化的非 `inline` 泛型入口 `nativeCallback<F>(fn: F)` 与 `tryNativeCallback<F>(fn: F)`（前置校验 `space->external_enabled`，保留尾随 Lambda 参数类型推导，发散 `Nothing` Lambda 自动归一为 `Unit` 返回，同时编译期拒绝裸非局部 `return`）。
  - 前端在类型明确处（含未被实例化的泛型模板体 AST 扫描）静态拦截可空函数类型、带接收器函数类型、非函数类型、`>24` 参数、`String`/`class`/`enum`/可空值/`InlineArray`/含引用 `struct`/`>16B` 按值 `struct`/闭包参数或返回、未具体化泛型参数 `T` 及无显式函数类型上下文的 `::nativeCallback` / `::tryNativeCallback`；
    `computeCallbackSigDesc` 在编译期统一计算 C 闭包帧偏移与 ARM64 HFA 分类，分别由 `c11_emitter.cpp` 生成静态 `YkCallbackSigDesc` 常量、由 `bytecode_emitter.cpp` 写入 `.ykb` `callback_sigs` 表。
- **单向无环所有权、活跃临时保活、GC 孤儿槽清扫与线程/`panic` 边界（[B8-6](../../adr/batch8/6：双模原生回调、非拥有槽生命周期与线程边界.md) 第 3~4 点）**：
  - `NativeCallback<F>` 持有内部 GC 对象 `YkCallbackHandle`（`YK_TYPE_CALLBACK_HANDLE`），仅由 `YkCallbackHandle` 单向强引用 `YkClosure*`；全局蹦床槽仅持非拥有指针，`gc_mark_all_roots` 绝不扫描静默槽位，从根源消除 `Component <-> Closure <-> NativeCallback` 引用环泄漏。
  - 分发期间通过挂入 `space->active_callbacks` 的栈上 `YkActiveCallbackCall` 节点精确保活当前活跃句柄与闭包（不污染 `space->top_frame` 源码栈回溯）；`active_calls > 0` 期间自调用 `cb.close()` 立即置句柄关闭并将槽位转入 `CLOSING`（严禁同帧新建回调抢占该槽位，亦拒绝后续对该地址的嵌套调用），待最外层 `active_calls` 归零后安全归还 `FREE`。
  - `gc_sweep` 回收未标记 `YK_TYPE_CALLBACK_HANDLE` 时直接调用内部 `ykrt_callback_sweep_orphan` 归还孤儿槽（不经 `YkFinalizerFn`），`yk_space_destroy` 调用 `ykrt_callback_destroy_space` 兜底清理空间残留槽位。
  - 槽位绑定创建时的 `owner_tid`：非注册系统线程或已关闭槽位闯入时向 `stderr` 输出清晰致命诊断并 `abort()`；
    同线程回调（含 `enter_depth == 0` 宿主消息循环顶层直调与多层同步重入）递增 `space->native_depth` 而不压入 `YkUnwindEntry`，未捕获 `panic` 完整打印源码调用栈、触发 `space->panic_hook` 后终止进程，而同一宿主空间内的 `yk_closure_call` 继续正常捕获并返回 `YK_ERR_PANIC`。
- **全量回归与验收**：扩展 `tests/ext_dll/ext_test.c` C 回调驱动，新增双模用例 `tests/cases/interop/std_ffi_native_callback.yk`（覆盖标量/浮点/24 参数栈溢出、`1B/3B/4B/8B/12B/16B` 与 `Vec3f`/`Vec2d` HFA 按值传参返回、`LastError` 保持、
  512 槽耗尽复用及真实 Win32 `EnumWindows` + 无头 `HWND_MESSAGE` `WndProc`）、`tests/unit/test_m6.cpp` 前端静态门禁与权限测试及 `tests/host/host_tests.cpp` 六大生命周期/GC 环/并发池锁/子进程跨线程与裸回调 `panic`/ACG 真实 Win32 回调测试：`xmake -j 2`、`xmake format-check`（97 文件）、
  `git diff --check` 与 `xmake test-all`（常规 + `YK_GC_STRESS=1` 双轮，单元 `108/108`、双模用例 `62/62`、M5 插件、`pure_aot_test`、`host_tests`）全部通过。

### M6.4

- **二进制与 ABI 版本演进**：运行时 ABI 由 `15` 升至 `16`，`.ykb` 由 `1.3` 升至 `1.4`，新增 `YK_OP_GLOBAL_IS_READY` 和热替换迁移元数据。版本号检查与旧版实际布局兼容性分别验证（R12）。
- **`.ykb` 加载期完备结构校验与逐指令验证器（`ykrt/vm/ykb_loader.c`）**：
  - 全面审计并加固所有节读取器：拦截整数乘法溢出与剩余字节下界不足、非法 UTF-8 序列、元数据字符串内嵌 `NUL`（仅运行时字符串常量池允许合法内嵌 `NUL`）、尾部冗余脏字节、非 2 的整数次幂对齐、
    越界 `type_idx` / `func_idx` / `global_idx` / `singleton_idx` / `external_idx` / `native_idx` / `import_idx` / `call_sig_idx` / `callback_sig_idx`、超出容器大小的字段/`ref_offsets`/`sub_fields`/枚举变体布局以及循环值类型图（迭代式 DFS 环检测）。
  - 实现覆盖全部操作码的逐指令验证遍 `validate_function`：拒绝任意未知操作码，严格核对单寄存器操作数与连续调用参数窗口（`CALL`、`VCALL`、`CALL_CLOSURE`、`CALL_IMPORT`、`RAW_ARRAY_COPY`、`STR_DECODE_NEXT`）`< fn->reg_count`、分支与跳转目标 PC（`JMP`、`BR_FALSE`）`< fn->insn_count`、行号表 PC 越界、
    聚合操作目标寄存器容量及全部模块表索引边界；任何失败路径经 `ykvm_free_module` 零泄漏释放并返回 `YK_ERR_BAD_BYTECODE`。
- **安全点多模块原子热替换、单事务共享泛型证明桥接与选择性初始化回滚（`ykrt/core/`、`ykrt/vm/`、`ykc/`）**：
  - 新增内部桥接头 `ykrt/core/dev_bridge.h`（不暴露于 `include/yaniko/`），提供 `YkProvenBodyTransition` 五元组 `{ importer_module, provider_module, body_key, expected_old_hash, proven_new_hash }` 与 `ykrt_space_hot_replace_modules_proven`，
    仅在单次替换事务内放行经 `ykdev`/`ykc` 重验通过的共享泛型体指纹变更，绝不绕过 `sig_hash` / `type_contract`，公开 API 传 `(NULL, 0)` 强制严格指纹相等。
  - 提交前在零状态污染的前提下完成安全点检查（`enter_depth == 0`、`native_depth == 0`、零活跃栈帧与活跃回调且满足 `pinned_thread_id`）、目标为已加载 VM 模块校验（拒绝热替换已加载 AOT `.ykn` 模块、未加载模块与重复批次）、宿主类型与 `@Native` 契约校验、
    类型物理布局/接口集/`itable` 槽签名/M5 多描述符泛型 `equality_key` 与共享特化拆分兼容性校验（并拦截删除仍有存活堆实例的类型）、顶层变量稳定键与类型布局校验，以及覆盖补丁模块、未更新 VM 模块与已加载 AOT 模块的全空间跨模块契约叠加校验。
  - 保留已就绪顶层值和单例身份，仅初始化新增项。初版在新增项初始化后才迁移旧对象分派；可恢复 `panic` 时恢复旧模块槽，但不会撤销初始化器对已有对象字段的写入（R04、R05）。
- **存量堆对象动态分派、闭包、`NativeCallback` 与跨模块导入表原子迁移（评审项 3）**：
  - 阶段 ②/③ 全部成功后进入零失败点原子提交：单次遍历 `space->gc_objects`，将所有兼容名义类型（`class`、`object`、`companion`、M5 泛型实例、纯值数组描述符、`var` 装箱盒、SAM 包装类）及兼容匿名对象（按 `外层函数稳定键 + 同接口集序号` 配对且捕获布局与分派兼容）的 `YkObjHeader::desc_and_mark` 原地重写为新 `YkTypeDesc*`（保留 GC mark 位、
    字段数据与身份哈希），使热替换前存活对象在 VM 与混跑 AOT 调用方下的接口 `itable` 分派及 `toString`/`equals`/`hashCode` `base_vtable` 分派立即进入新实现。
  - 同步扫描堆上 `YkClosure`（含已被打开的 `std.ffi.NativeCallback` 持有的闭包，原地保持同一裸 C 函数指针地址）：命名函数/方法/适配器闭包与签名及捕获环境布局一致的兼容 Lambda 原地更新 `vm_ctx`（及环境对象 `YkTypeDesc*`）至新模块；
    签名或捕获列表改变的不兼容旧 Lambda 保留指向移入 `retired_modules` 的旧模块，旧模块清零自身 `globals`/`singletons` 强引用但保留字节码、常量池字符串 GC 根与描述符，并安装链式折叠的 `global_forward`/`singleton_forward`/`func_forward` 转发至最新活跃槽位，同时原子重绑全空间 AOT `import_vm_targets` 与 VM `imports`。
- **全量回归与验收**：新增 `tests/unit/test_m6.cpp`（`.ykb` 版本策略与 `1.3` 向后兼容装载/热替换拒绝、16B 与头尾逐字节截断扫描、全节计数溢出/UTF-8/对齐/表索引与逐指令操作码及寄存器窗口越界负向矩阵、`dev_bridge.h` 单事务五元组证明与 M5 `equality_key`/共享描述符拆分拒绝测试）
  与 `tests/host/host_tests.cpp`（常规与 `gcStress=1` 下存量 `Button : Drawable` 及匿名对象在 VM + AOT 混跑调用方的 `itable`/`base_vtable` 迁移、单例身份与永久失败态保持、前插新 `@Native val` + 新顶层 `val` 的阶段 ②->③ 选择性初始化、阶段 ②/③ `panic` 原子回滚、
  打开的 `NativeCallback` 与兼容/不兼容 Lambda 跨多轮强制 GC 执行、多模块成批联动热替换及 10 类非安全点与不兼容变更拒绝矩阵）：`xmake -j 2`、`xmake format-check`（98 文件）、`git diff --check` 与 `xmake test-all`（常规 + `YK_GC_STRESS=1` 双轮，单元 `110/110`、双模用例 `62/62`、M5 插件、`pure_aot_test`、
  `host_tests`）全部通过。

### M6.5

- **`include/yaniko/compiler.h` 定稿与编译快照扩展（`include/yaniko/compiler.h`、`ykc/compiler_api.cpp`、`ykc/frontend/`）**：
  - 定稿纯 C11 头 `include/yaniko/compiler.h`（定义 `YK_COMPILER_ABI_VERSION = 1u`，经 `tests/c_header_check.c` 在 `-std=c11 -Wpedantic -pedantic-errors` 下严格校验），
    在 `yk_compile` / `yk_compile_module` / `yk_compile_with_plugins` / `yk_compile_linked` 边界 100% 拦截 C++ 异常并保证重复内存编译零泄漏。
  - `YkCompileResult` 内部同步生成 `CompiledContractSnapshot`（覆盖 LIR 剪枝后的实际引用 `importedFuncs`、`exportedFuncs`、类型/函数体/宿主类型/`@Native` 契约及导出泛型模板位置索引），无需在后台线程触碰 `YkSpace*` 即可供 `ykdev` 完成完整拓扑增量比对。
- **`ykdev/` 热更新编排库与 `include/yaniko/dev.h`（[LANG.md §10](../../LANG.md)、[B8-2](../../adr/batch8/2：泛型依赖粒度、函数体契约与热替换兼容性.md)）**：
  - 新增纯 C11 头 `include/yaniko/dev.h`（`YK_DEV_ABI_VERSION = 1u`，接入 `tests/c_header_check.c`）与静态库 `target("ykdev")`（仅接入 `yani`、`yk_tests`、`host_tests`，保持最小生产壳 `yani-host.exe` 与 `ykrt_core` / `ykrt_vm` 零开发库依赖）。
  - 支持多模块 DAG 注册（含 `is_api` 可见性传递、可选 `YkPluginPass` 插件、磁盘目录/文件列表/内存源码字节码模块与注册后即可销毁 `YkCompileResult` 的已装载 AOT 下游模块）、Win32 重叠 `ReadDirectoryChangesW` 后台目录监视（首次内核 IRP 就绪同步屏障、防抖合并与内容哈希去重，避免无改动保存触发冗余重编）
    以及宿主主动通知 `yk_dev_set_module_sources` / `yk_dev_notify_file_changed`。
  - 后台编译线程绝不读写 `YkSpace*`，基于不可变活跃图快照执行单遍拓扑增量重编与精确兼容性判定：
    - 模块内校验（Check A）：精确配对名义/局部名义类型与顶层全局变量，拦截 `struct`/`enum`/`class` 物理布局变化、实现接口集与 `itable` 槽签名/顺序变化、`equality_key` 变化、M5 分派描述符映射拆分以及既有顶层变量/`@Native val` 类型或种类变化，返回 `YK_DEV_STATUS_RESTART_REQUIRED`。
    - 跨模块拓扑传播（Check B）：按细粒度依赖区分未消费与已消费契约——未消费的 `const val`、未调用 `inline` 函数或未省略默认参数变化不触发下游重编也不拒绝 AOT 下游；
      凡实际内嵌了已变化 `inline` 体、省略默认参数、已消费 `const val`（顶层、`object`、`companion`）或本地特化泛型（值特化、M5 引用绑定分歧特化、复合见证回退特化）的下游，若为字节码模块则自动升级入同批联动重编，若为 AOT 模块则明确返回 `YK_DEV_STATUS_RESTART_REQUIRED`。
    - 共享泛型调用重验（`verifySharedGenericDeps`）：对未重编下游（尤其 AOT 下游）记录的每组 `(templateKey, logicalTypeArgs[])`，在 `TypeChecker` 内解析还原完整逻辑实参（含下游内部私有/模块内名义类型）并执行实例化探针，同步重验静态类型检查、[B7-8](../../adr/batch7/8：共享证明与相等性依赖.md) HIR 共享许可证明（拦截新增重载导致的特化回退）
      及含 `TypeWitness` 槽位逻辑绑定与插件 `$context` 隐藏参数的 `exportSymbolKey` / `sigHash`；全部通过时对照当前生效快照签发单事务 `YkProvenBodyTransition`，失败时将字节码下游升级重编或对 AOT 下游报告 `YK_DEV_STATUS_RESTART_REQUIRED`。
  - 宿主线程在安全点调用 `yk_dev_poll` / `yk_dev_wait_and_poll` 提交 `ykrt_space_hot_replace_modules_proven`：仅当返回 `YK_OK` 时推进会话活跃快照代数；预检拒绝或阶段 ②/③ `panic` 回滚时保留原活跃快照，确保后续修复继续对照真实存活空间增量比对。
- **`yani run --watch` CLI 接入（`cli/main.cpp`）**：
  - 接入 `ykdev` 支持单文件与 `yaniko.module.yaml` 多模块工程监听热替换（兼容 `--plugin=<dll>`，明确拒绝 `--watch` + `--aot`），提供非交互自动化测试参数 `--watch-max-events=<N>`、`--watch-timeout-ms=<ms>`、`--on-reload=<func>` 与 `--no-rerun-main`；
    所有 `[watch]` 状态、编译诊断与拒绝原因统一输出并刷新至 `stderr`，保持 `stdout` 纯净程序输出，编译错误或热替换拒绝均不使监听会话退出。
- **全量回归与验收**：新增 `tests/unit/test_m6.cpp`（`compiler.h` C11 边界/结构化诊断/64 轮重复多模块内存编译无泄漏测试、`ykdev` 未消费与已消费顶层/`object`/`companion` `const val` + `inline` + 默认参数 + 特化泛型联动重编与 AOT `B8-2` 共享泛型重验/重载破坏共享/`<A, B>` 见证槽交换拒绝恢复测试、
  真实子进程 `yani.exe run --watch` 跨语法错误与布局拒绝恢复并保留状态计数退出码 `0` 集成测试）及 `tests/host/host_tests.cpp`（常规与 `gcStress=1` 下 `dev.h` 嵌入宿主存量 `Button : Drawable` 对象、单例身份、`@Native val`、打开的 `NativeCallback` 与 AOT 下游混跑热更新全矩阵）：`xmake -j 2`、
  `xmake format-check`（100 文件）、`git diff --check` 与 `xmake test-all`（常规 + `YK_GC_STRESS=1` 双轮，单元 `113/113`、双模用例 `62/62`、M5 插件、`pure_aot_test`、`host_tests`）全部通过。

### M6.6

- **`.yklib` 二进制容器格式与 `ykrt_core` 纯 C11 提取装载（`ykrt/core/yklib_format.h`、`ykrt/core/yklib_loader.c`、`include/yaniko/runtime.h`）**：
  - 定型确定性、8 字节对齐的 `.yklib` 归档格式（`YK_YKLIB_FORMAT_VERSION = 1u`）：64 字节外层头采用独立 8 字节魔数 `"YKLIB\x01\x07\x21"`（与 `.ykb` `0D 00 07 21` 及 `.ykn` PE `"MZ"` 即时区分），内嵌五大 ABI 版本号（`YK_COMPILER_ABI_VERSION`、`YK_RUNTIME_ABI_VERSION`、
    `YK_BYTECODE_MAJOR_VERSION`、`YK_YKB_FORMAT_MINOR`、`YK_PLUGIN_ABI_VERSION`）、24 字节定长节表（`kind`、`arch`、`offset`、`size`，严格校验无越界与无重叠）及覆盖头部之后全部字节的 64 位 FNV-1a 载荷校验和。
  - 包含四类节：`SEC_MANIFEST_CONTRACT (1)`（模块名、版本、直接依赖 `(name, is_api)`、所需外部 Win32/C DLL 符号、权威导出函数签名/类型布局/体契约哈希表、宿主类型契约与 `@Native` 需求表）、`SEC_TYPED_HIR (2)`（零 `.yk` 源码文本的二进制剥离公开/可复用接口与展开前模板段）、`SEC_BYTECODE (3)`（预编译 `.ykb` 字节码）
    与 `SEC_AOT_IMAGE (4)`（按 `x64` / `arm64` 标记的零个或多个 `.ykn` PE 原生映像）。
  - `runtime.h` 与 `ykrt_core` 提供零 `ykc` / `ykrt_vm` 符号依赖的纯 C11 接口 `yk_yklib_validate`、`yk_yklib_extract_bytecode`、`yk_yklib_extract_aot`、
    `yk_space_load_yklib` 与 `yk_space_load_yklib_file`（`yk_space_load_module(_file)` 与 `yani-host.exe` 亦支持按魔数自动识别并按空间形态提取装载 `.yklib`）。
- **初版以剥离后的 AST、预计算语义及插件变换计划恢复无源码模板**（与 [B8-10](../../adr/batch8/10：预编译包中的符号化TypedHIR.md) 的目标不同）：
  - 彻底剥离非 `inline`/非泛型普通函数体、私有辅助函数体与初始化表达式，不携带任何原始 `.yk` 源码或注释文本；
    同时完整保留每文件 `namespace` 与 `import` / `import as` 声明点绑定作用域、`public` 与 `@PublishedApi internal` 类型/函数/构造器/属性/扩展/注解类、预求值 `const val`（顶层、`object`、`companion`）、默认参数表达式、展开前泛型与 `inline` 模板树、
    `TypeWitness` 按需见证与特化回退标记（`precomputedNeedsWitness` / `precomputedForceSpecialize` / `precomputedNeedsRuntimeType`）及插件执行后的 `ModulePlan`（`prepend_parameter` `$context` 提供者与传播位、`SymbolicExpr` 替换树及 `BodyEdit` 层）。
  - 对含非公开存储字段、`init` 块或字段默认值的 `public struct` / `public class`，保留不透明私有存储字段布局项（偏移、大小、对齐、`Private` 可见性、`hasStrippedDefault`、`hasStrippedInitBlock`），确保下游重算 `computeTypeLayoutHash` 与上游逐位一致且 `zeroed<T>()` 准确拒绝非平凡结构体；
    对存在模块内非公开实现子类型的 `public sealed interface` 保留 `hasHiddenSealedSubtype` 位，保证下游无 `else` 的 `when` 穷尽性检查 100% 健全。
- **无源码下游编译接口、防篡改交叉校验、`yani pack` 与全链路消费（`include/yaniko/compiler.h`、`include/yaniko/plugin.h`、`include/yaniko/dev.h`、`ykc/common/manifest.*`、`cli/main.cpp`）**：
  - 消费期恢复 `ModulePlan`，不重复运行上游编译器插件。校验归档结构、版本、模块身份和依赖，交叉核对清单契约、内嵌产物头及模板恢复后重算的签名、布局与函数体指纹。
  - `yaniko.module.yaml` 支持 `targets: [x64, arm64]` 与 `dependencies` 直接引用 `.yklib` 路径（严格遵守 [B5-1](../../adr/batch5/1：yani.yaml模块清单与依赖隔离边界.md) `api: false` 传递性编译隔离）；
    新增非交互式 `yani pack [target] [--out <file.yklib|dir>] [--target <x64|arm64|x64,arm64>] [--bytecode-only] [--plugin=<dll>...]`，并在 `yani build`、`yani run`（VM、`--aot`、`--watch`）、
    `yani test` 与 `yani-host` 中无缝提取对应形态/架构产物装载或构建（缺失请求目标架构 `.ykn` 时以清晰英文诊断拒绝）。
- **专项与全量回归验收**：新增 `tests/unit/test_m6.cpp`（涵盖 M5 `guard`+`context` 插件织入、`TypeWitness` 共享泛型、值特化与引用重载分歧特化、`public inline` + `@PublishedApi` + `import as`、默认参数、顶层/`object`/`companion` `const val`、带私有字段 `struct`、
  `sealed interface` 的 `richlib.yklib` 双架构打包并**物理 `remove_all` 删除上游源码目录**后，在 `yani run` VM/AOT、`yani build` x64/arm64 交叉构建、`yani-host` 直装/混装、`yani test` 双模套件、`YkDevSession` 热更新及 `B5-1` 私有依赖隔离下全量通过，
  外加损坏/五大 ABI 失配/缺架构/三重契约哈希篡改/冷混装版本偏移/`zeroed` 与 `sealed` 可见性健全性负向矩阵）及 `tests/host/host_tests.cpp`（物理删源后四象限 AOT `.yklib` + VM `.ykb` / VM `.yklib` + AOT `.ykn` 混跑与 C++20 `bind.hpp` 强类型交互矩阵）：`xmake -j 2`、`xmake format-check`（105 文件）、
  `git diff --check` 与 `xmake test-all`（常规 + `YK_GC_STRESS=1` 双轮，单元 `115/115`、双模用例 `62/62`、M5 插件、`pure_aot_test`、`host_tests`）全部通过。

#### 初版回归、符号隔离与性能基线对照

- **组件符号隔离与初版 ABI**：
  - `xmake.lua` 中 `target("ykrt_core")` 的 `after_build` 归档未定义符号扫描升级为同时拦截 `ykrt_vm`（`ykvm_` / `yk_vm_` / `ykb_` / `yk_vm_install`）与 `ykc` / `ykdev`（`yk_compile` / `yk_plugin_` / `yk_dev_` / `@yk@@` / `_ZN2yk`）符号引用，实测零违规引用。
  - 初审基线：`YK_RUNTIME_ABI_VERSION = 16`、`.ykb` 格式 `1.4`、`YK_COMPILER_ABI_VERSION = 1`、`YK_DEV_ABI_VERSION = 1`、`YK_PLUGIN_ABI_VERSION = 7`、`YK_YKLIB_FORMAT_VERSION = 1`。尚未冻结。
- **`tests/bench.ps1` 性能复测与 M5 / M5pre 对照**（Windows x64 Release MD，`xmake build -j 2 yk_bench` + `tests/bench.ps1` 三进程中位数，时间单位 ms，峰值工作集 MiB）：

| 编译负载 | M5 首次 / 重复（检查+内联） | M6 首次 / 重复（检查+内联） | 重复隔离 | 重复模板 | 重复比较 | 重复契约 | 重复校验 | 共享 / 特化 | 峰值 MiB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 普通负载 | 29.357 / 27.480 | 27.242 / 25.327 | 13.306 | 7.845 | <0.001 | 0.446 | 0.169 | 0 / 1 | 27.86 |
| 32 公开泛型 | 26.736 / 24.511 | 23.677 / 22.783 | 12.060 | 8.101 | <0.001 | 0.747 | 0.061 | 32 / 0 | 27.93 |
| 8 引用实参 | 20.617 / 19.201 | 17.898 / 17.674 | 12.286 | 7.475 | 0.032 | 0.330 | 0.057 | 1 / 0 | 27.93 |
| 32 引用实参 | 23.076 / 21.932 | 20.523 / 20.829 | 13.601 | 7.537 | 0.087 | 0.349 | 0.066 | 1 / 0 | 27.93 |
| 128 引用实参 | 42.405 / 41.201 | 40.035 / 40.693 | 23.713 | 8.069 | 0.313 | 0.413 | 0.102 | 1 / 0 | 28.99 |

  - 其余阶段（普通重复）：`std` 解析 `6.320 ms`、总解析 `7.946 ms`、LIR 降级 `2.301 ms`、字节码生成 `0.654 ms`、C11 生成 `9.116 ms`；外部 Clang `973.141 ms`、LLD `48.299 ms`。
    新增按需 `TypeWitness` 需求传播、细粒度跨模块依赖记录与宿主公开契约表生成后，各编译负载耗时相较 M5 结项基线均未回退（小幅下降约 1%~8%，处于同机波动与内联/契约路径收紧范围内）。
  - **VM 与 GC 基准对照（相对 [M5pre.2](../m5pre.md)）**：VM 10 万轮 `math` / `call` / `alloc` 分别为 `1.856` / `4.998` / `8.055 ms`（M5pre 基线 `1.856` / `4.806` / `8.021 ms`）；
    GC `1000` 对象（10% / 80% 存活，0% / 50% Wrapper）耗时 `0.0054 / 0.0068 ms` 与 `0.0073 / 0.0073 ms`，`10000` 对象耗时 `0.0542 / 0.0704 ms` 与 `0.0774 / 0.0875 ms`（M5pre 基线 `0.0526 / 0.0540 ms` 与 `0.0913 / 0.0958 ms`），
    0% Wrapper 存活字节与堆块占用同基线完全一致（50% Wrapper 因 `YkNativeHandle` 增加 8 字节 `type_tag` 使单句柄由 48B 增至 56B）。
- **文档同步与全量验收**：同步更新 [ARCHITECTURE.md](../../ARCHITECTURE.md)、[README.md](../../../README.md) 与 [ROADMAP.md](../ROADMAP.md)；
  复跑 `xmake -j 2`、`xmake format-check`（105 文件）、`git diff --check`、`xmake test-all`（常规 + `YK_GC_STRESS=1` 双轮全绿）及历史批次 ADR 未改动校验全部通过。

---

## 各批整改

架构整改记录（对照 `3393a85` 初审打回项）

### 第一批：统一调用契约、宿主导出函数句柄、闭包真实签名与 `.ykb 2.0` / ABI 17（R01 / R03 / R12-阶段1）

- **真实历史产物冻结与协议同步升版（[B8-11](../../adr/batch8/11：强契约产物的版本迁移.md)）**：
  - 改动生成端前，先用 `78ae01c`（与 `3393a85` 同协议）真实编译打包产出 `tests/fixtures/legacy_m6_v1/`（`legacypkg_v1_4.ykb`、`legacypkg_abi16_x64.ykn`、`legacypkg_abi16_arm64.ykn`、`legacypkg_fmt1.yklib` 及复现说明 `README.md`）。
  - `YK_RUNTIME_ABI_VERSION` 由 `16` 升至 `17`，`.ykb` 由 `1.4` 升至 `2.0`（`YK_BYTECODE_MAJOR_VERSION = 2`、`YK_YKB_FORMAT_MINOR = 0`）；`ykb_loader.c` 移除全部 `1.x` 兼容分支并在 8 字节头部立即拒绝非 `2.x` 产物（冷装载与热替换一致），`.ykn` 双装载路径在初始化前拒绝 ABI 16 映像。
- **独立内部调用契约模块与宿主导出句柄（[B8-7](../../adr/batch8/7：宿主导出调用与闭包签名契约.md)）**：
  - 抽离纯 C11 模块 `ykrt/core/host_call.{h,c}`（零 `ykrt_vm`/`ykc`/`ykdev` 符号依赖）；`.ykn` 与 `.ykb 2.0` 输出顶层 `YkHostExportFuncDesc`（记录限定名、根命名空间短名、可见性、插件隐藏 `$context` 标记、逻辑源参数签名、返回签名、导出键与 `sig_hash`）以及专用 `main` 和插件单元测试入口表 `test_entries`。
  - `runtime.h` 移除无签名 5 参 `yk_space_call`，新增 `YkFuncHandle`、`yk_space_resolve_func`、`yk_func_handle_release`、`yk_func_handle_call`、6 参强签名 `yk_space_call`、
    `yk_space_unbind_call` 与 `yk_space_call_test_entry`（`bind.h` 与 `bind.hpp` 同步提供 `YK_RESOLVE_FUNC` / `YK_CALL_FUNC` 与 `yk::FuncHandle<R(Args...)>`）。仅按完整参数类型唯一消解重载，随后核对返回类型；拒绝非 `public`（含 `@PublishedApi internal`）、歧义与插件隐藏 `$context` 入口；
    显式句柄与去重隐式调用绑定共同受 VM 与 `ykdev` 热替换保护。
- **闭包真实签名证据与全边界深度校验（[B8-7](../../adr/batch8/7：宿主导出调用与闭包签名契约.md)）**：
  - `YkClosure` 新增规范函数签名 `type_sig`（`ClosureCreate` 类型含外层泛型参数 `T` 时按具体逻辑实参特化，杜绝擦除为 `Fn(AnyRef)->AnyRef`）；宿主、VM（`.ykb 2.0` 校验器强制核验 `CLOSURE_NEW` 目标签名非空，兼容热替换同步迁移）、AOT 创建闭包均填入真实规范签名；
    `runtime.h` 移除无签名 4 参 `yk_closure_call`，改为 5 参强签名 `yk_closure_call` 并在 `@Native val`/`fun`（含返回值与复合结构嵌套闭包）、句柄调用、构造、属性、方法、`YkValueRoot` 全边界递归核验空间归属与真实闭包签名（顺带修复 `InlineArray<Fn(...)->R,N>` 逗号扫描器对 `->` 的嵌套计数缺陷）。

### 第二批：模块映像、装载实例与执行版本分离，失败永久隔离及退役可达性回收（R02 / R07 / B8-9 / B8-4）

- **协议升版**：`YK_RUNTIME_ABI_VERSION` 由 `17` 升至 `18`（`YkModuleInitFn` / `YkAotFuncFn` 增加实例号参数，`YkFrame`、`YkTypeDesc`、`YkClosure`、`YkModuleDesc`、`YkRuntimeApi` 布局变化），头检查与 R12 单测断言同步更新；ABI 16/17 的 `.ykn` 在初始化前拒绝。
- **映像与实例分离（`ykrt/core/module_instance.{h,c}`）**：
  - 删除映像 `.data` 内的 `ykc_rt.module_slot_id` / `YK_MODULE_SLOT`；同一份 `ykrt` 重复握手不再改写映像内函数表。`YkLoadedImage` 只是可跨空间共享的只读映像与引用计数，字节映像按 SHA-256 去重，不再为失败实例另开槽位。
  - 每次进入阶段 ②/③ 的 `.ykn` 装载分配独立 `YkAotModuleInstance` 与空间内实例号（存活与退役期间不复用），持有全局区、就绪状态、单例、原生/外部/导入表和本模块类型描述符副本（重定位 `sub_fields` / `elem_desc` / `enum_variants` 并写入 `aot_inst_id`）。
  - 实例号经四条路径显式传递：生成函数首参 `YkSpace*` 后的 `uint32_t yk_inst`；导入槽 `YkAotImportSlot { fn, call_inst_id }`（目标为 VM 时为导入方自身实例号，调用点不分支）；AOT 闭包 `origin = AOT` 且 `vm_ctx` 携带实例号；对象头描述符副本的 `aot_inst_id`，供 `yk_vcall`、`yk_any_*` 与 VM 直调 itable 使用。
    `yk_aot_alloc` / `yk_aot_raw_array_new` 按静态描述符的 `module_td_index` O(1) 盖上实例副本。
  - 失败实例撤出活跃表、`failed = 1`、全局区清零、就绪状态与单例置为失败；AOT 的全局区、就绪检查与单例入口以及 VM 的 `LOAD_GLOBAL` / `STORE_GLOBAL` / `GET_SINGLETON` 对失败实例一律确定性 `panic`，从不转发到同名新实例。
- **退役版本按真实可达性回收**：
  - 删除对退役模块常量池的无条件强根扫描。GC 以活跃模块、活跃帧（`YkFrame::inst_id` 与 VM 执行帧所属版本）、复合值根描述符为根，标记对象时同步标记其描述符所属实例或 VM 版本，标记闭包时按来源标记实例或版本；退役 VM 版本首次被标记时才追踪其常量串、导入目标与折叠后的转发目标（`YkVmForward` 直接指向最终解析版本，热替换提交时折叠旧链）。
  - 物理释放严格排在未标记对象清扫、Finalizer 与孤儿回调槽注销、`pending_host_cleanups` 排空之后；未标记的失败 AOT 实例归还映像引用（归零即 `FreeLibrary` 或删除展开表并 `VirtualFree`），未标记的退役 VM 版本释放模块与描述符。
- **回归测试**：新增 `tests/host/batch2_instance_tests.cpp`（含 `host_tests --only-batch2` 与 ACG 子进程），修复前后结果见 R02 / R07 条目。全量 `xmake test-all`（常规 + `YK_GC_STRESS=1`）在本批代码上通过：M5 插件、`yk_tests` 单元 `118/118` 与双模用例 `62/62`、`pure_aot_test`、`host_tests`。

### 第三批：热替换一致候选执行视图、回滚事务与共享静态兼容判定（R04 / R05 / R11 / B8-8）

- **共享静态判定器（`ykrt/vm/vm_compat.{h,c}`）**：合并原 `ykdev/dev_session.cpp` 与 `vm.c` 各自维护的类型配对、物理布局、`itable` 槽签名、`equality_key`、泛型分派描述符拆分、闭包环境配对与顶层变量/单例匹配，不接受也不读写空间。判定器输出迁移计划和需由运行时在安全点核对的存活条件（删除接口、删除类型、同 `type_id` 拆分）；
  ykdev 在整批组装后以同一批次作用域调用，VM 提交时调用后再核对存活堆。
- **热替换事务（`ykrt/vm/vm_hotswap.c`、`ykrt/vm/vm_internal.h`、`ykrt/core/hot_swap_support.c`）**：
  - 整批静态预检通过后、物化新增 `@Native val` 之前进入候选视图：切换活跃模块槽，交换未更新 VM 模块与退役版本的导入，旧版本临时转发到候选，快照后重绑活跃 AOT 实例的 VM 导入目标，并把存量对象描述符、兼容闭包与复合值根切换到候选，写入撤销日志。日志中的存量对象在候选期间是 GC 临时根；候选期间新建的对象和闭包不进日志，失败后继续归失败候选所有。
  - 全部成功后零分配发布（退役旧版本、折叠转发、提交函数体特许）；可恢复 `panic` 时逆序恢复模块槽、导入、转发、AOT 路由、对象分派与闭包，失败候选转为失败退役版本，丢弃本批 `YkProvenBodyTransition`，不推进代数；新版本持有独立的全局区与单例槽，因此顶层绑定与单例状态自然回到旧值，已有对象字段与数组元素的写入保留。
  - `yk_tests` 的 `YK_FAULT_TEST` 副本同时编译 `vm.c` 与 `vm_hotswap.c`，`vm_internal.h` 为新增内部非 `static` 符号提供改名，避免与 `ykrt_vm` 库重复。
- **回归测试**：新增 `tests/host/batch3_hotswap_tests.cpp`（`host_tests --only-batch3`），修复前后结果见 R04 / R05 / R11 条目。

### 第四批：`ykdev` 请求身份、基础代数与确定性交错控制（R06）

- 每个 `PreparedCandidate` 记录 `requestSeq`、`baseGeneration`、`baseSpaceHotSwapGen` 与逐模块的已编译源码指纹。工作线程发布前、宿主线程 `poll()` 提交前都核对 `requestSeq == 最新请求` 且 `baseGeneration == 当前活跃代数`；
  `poll()` 另在宿主线程读取空间的热替换代数（`ykrt_space_hot_swap_generation`，每次 VM 热替换成功递增），宿主绕过 ykdev 直接替换后丢弃旧候选并报告 `YK_DEV_STATUS_RESTART_REQUIRED`。
- 最新源码回到活跃版本（`A -> B -> A`）时清空未提交候选；连续相同保存时把已按同一组源码与活跃代数编译的候选续期到最新请求，不重复编译。过期错误候选同样丢弃。
- 内部测试钩子 `ykdev/dev_test_hooks.hpp`（不在公开 `dev.h`）在编译前、发布前、发布后以无锁状态回调，测试用条件变量停靠工作线程控制时序。
- **回归测试**：新增 `tests/host/batch4_dev_tests.cpp`（`host_tests --only-batch4`），修复前后结果见 R06 条目。

### 第五批：空间线程访问统一门禁、C++ 空间级类型映射与运行期函数指针绑定生命周期（R08 / R09 / R13）

- **协议升版**：`YK_RUNTIME_ABI_VERSION` 由 `18` 升至 `19`（多个公开入口由 `void` 改为返回 `YkStatus`，新增 `YkNativeExFn`、`yk_space_bind_native_ex`、`yk_space_set_host_context` / `yk_space_get_host_context`）；`c_header_check.c` 以函数指针形式核对全部新签名，R12 单测断言同步更新。
- **线程门禁（R08）**：`ykrt_space_check_thread_access` / `ykrt_space_check_thread_affinity` 在被固定到其他线程时只返回 `YK_ERR_DENIED`，不再写 `last_error`；参数错误诊断前以 `ykrt_space_thread_owns` 判断是否允许写空间。
  门禁覆盖配置、绑定、提供项、外部能力与搜索目录、GC 根、复合值根、触发 GC、分配、装载、替换、调用与销毁全部入口，`yk_space_destroy`、`yk_space_set_panic_hook`、`yk_space_set_vm_max_frames`、`yk_space_set_external_enabled`、`yk_space_set_gc_stress`、`yk_root_add` / `yk_root_remove`、
  `yk_gc_collect`、`yk_value_root_destroy` 改为返回 `YkStatus`，`yk_gc_step` 被拒时返回 `-1`，规则写入 `runtime.h` 注释。同线程重入、解绑后空闲迁移与 `NativeCallback` 注册线程约束不变；其他线程正在执行时进入仍终止进程。
- **带载荷原生绑定（R13 / 纯 C11）**：空间注册表与每个已绑定的 AOT 实例 / VM 执行版本各持一份 `YkNativeBinding` 引用（`YkBoundNative { fn, binding }`），注册失败立即调用 `cleanup`，重绑只释放注册表持有的旧引用，最后一份引用在实例或版本释放时于宿主清理上下文中清理，空间销毁兜底。
- **空间级宿主上下文槽与 `bind.hpp` 去全局可变态（R09 / R13）**：删除进程级 `dynamicHostTypeSigSlot<T>()` 与 64 槽 `RuntimeFnPtrPool`。C++ 动态类型映射存放在经宿主上下文槽归空间所有的 `SpaceBindContext`，只在 `yk_space_bind_type` 成功后登记；
  签名在带空间参数的 `bind.hpp` 入口内以线程局部 `SigSpaceScope` 按该空间解析，描述器（struct / enum / class 契约与 `HostArg::val`）改为延迟到 `bind_to(space)` 或交给具体空间时才解析成员签名。`space.bind("name", fnPtr)` 改走 `yk_space_bind_native_ex`，函数地址作为载荷，零静态槽、零动态机器码。
- **回归测试**：新增 `tests/host/batch5_thread_bind_tests.cpp`（`host_tests --only-batch5`），修复前后结果见 R08 / R09 / R13 条目。

### 第六批：`.yklib` 内嵌产物逐项校验与 `.ykn` 映像元数据（R12-阶段2）；符号化 Typed HIR（R10）未落地

- **协议升版**：`YK_RUNTIME_ABI_VERSION` 由 `19` 升至 `20`。C11 后端为每个 `.ykn` 生成 256 字节的 `.ykmeta` 节（魔数 `YKNMETA1`、元数据版本、运行时 ABI、模块名，布局见 `ykrt/core/image_meta.h`），`lld-link` 以 `/INCLUDE:ykc_image_meta` 保留；ABI 19 及更早的映像没有该节。
  `.yklib` 外层格式仍为 `1`（见 R12 条目）。
- **装载前核对（`pe_loader.c`）**：文件与内存两条路径在调用映像握手函数前读取已映射映像的 `.ykmeta`，ABI 不符或缺失即拒绝（缺失时沿用旧版映像 ABI 探测，诊断报告其实际 ABI 及重建要求），握手后核对描述符模块名与 `.ykmeta` 一致。
- **包内产物逐项校验（`yklib_loader.c`、`yklib_archive.cpp`）**：外层头之外，运行时侧（包校验、切片提取、空间直装，以及编译侧经它的前置校验）核对内嵌 `.ykb` 的主次版本与外层头及运行时一致、模块名与清单一致，内嵌 `.ykn` 的 `.ykmeta` ABI、模块名与 PE 机器类型；编译侧 `validateAndLoadYklib` 在清单解析后同样核对，`assembleYklibArchive` 在打包端拒绝混装。
  外层版本不符的诊断补充「repack the module with a matching toolchain」。
- **回归测试**：新增 `m6_batch6_r12_yklib_format1_and_mixed_archive_rejection`（`yk_tests`；`tests/main.cpp` 新增 `--only <名称片段>` 供针对性运行）。
  修复前（仅撤去本批新增的内嵌产物校验，其余代码相同）：当前外层头混装真实 `.ykb 1.4`、ABI 16 x64 / arm64 `.ykn` 或其他模块（`std`）产物的归档均通过 `yk_yklib_validate` 与切片提取，混装旧 `.ykn` 或他模块 `.ykn` 的包可被无源码编译消费，VM / AOT 直装分别成功装入未被替换的另一半产物（模块可调用），混入的 `std.ykn` 被当作 `legacypkg` 的 AOT 切片装载；
  修复后上述 5 类混装与真实格式 1 旧包在全部入口执行前拒绝，诊断分别指明版本、缺失的 `.ykmeta` 或模块归属。
- **R10 未落地的原因与设计要点**：
  - 现状：模板段是剥离私有实现后的 AST，下游把它当作依赖文件重新检查；插件结果以逻辑层计划另存。依赖类型实参的调用在 LANG §8 下要在实例化时重新决议、结果类型也可依赖实参，因此消费方必须能在没有 AST 的情况下对依赖子树做类型检查和 HIR 生成。
  - 计划中的落地方式（未实施）：生产端在插件变换后、内联前以「类型参数占位」模式检查模板，生成符号化树（已定绑定以 `(module, namespace, ownerChain, symbolKey)` 锁定，依赖节点保存定义处候选集、约束与待诊断状态）；消费端新增实例化器，按具体实参替换类型、在锁定候选集上复用检查器的重载排序选择目标、生成 HIR 并接入 `TypeWitness` 与 `hir_sharing.cpp` 共享证明；
    同时以符号化表示重算 [B7-5](../../adr/batch7/5：插件变换后的模块契约与函数体指纹.md) 指纹，切换完成后 `.yklib` 升至格式 `2` 并拒绝格式 `1`。
  - 阻塞点：依赖子树的类型检查需要覆盖模板中可出现的全部表达式与语句形态（循环、`when`、Lambda 捕获、智能转换、解构、值 / 引用实参的不同降级等），现有检查器直接读取 AST 字段，无法在不重写的前提下复用。这超出本轮可交付范围，需主人确认排期，或裁决是否接受分阶段方案（例如先限定可打包模板的构造范围，超出范围时按 B8-10「缺少必要语义时拒绝打包」处理）。

### 终验与交付（第二至第六批）

均在同一最终代码上执行（工作树未提交）。

- **构建**：Windows x64 Release MD `xmake build -r -j 2` 全量重建通过；
  构建期 `ykrt_core` 符号隔离检查通过（零 `ykrt_vm` / `ykc` / `ykdev` 引用），`c_header_check`（C11 `-Wpedantic -pedantic-errors`，以函数指针核对第五批新签名）与 `c_aot_image_header_check`（`-ffreestanding -nostdlibinc`）通过。
- **ARM64**：`xmake f -a arm64` 交叉构建 `ykrt_core`（含 ARM64 `callback_trampoline` 汇编入口与符号隔离检查）、`ykrt_vm`、`ykimage_support_arm64.obj`、`ykc`、`ykdev`、`yani.exe` / `yani-host.exe`（Aarch64 PE）、`c_header_check`、`c_aot_image_header_check` 通过；
  x64 `yani` 交叉生成的 ARM64 `.ykn` 为 `0xAA64` 且 `.ykmeta` 记录 ABI 20，`yani pack --target x64,arm64` 产物通过 `yk_yklib_validate` 与双架构切片提取。测试程序的 ARM64 交叉构建因交叉模式不生成 `yk_std_sources.hpp` 而无法编译（初审基线即如此）。**ARM64 未实机运行。**
- **全量测试**：`xmake test-all` 常规与 `YK_GC_STRESS=1` 两轮全部通过：M5 插件；`yk_tests` 单元 `119/119`、双模用例 `62/62`（VM + AOT 文件 / 字节）；`pure_aot_test`（纯 C11 宿主、纯 AOT）；
  `host_tests`（C++20 `bind.hpp`、VM / AOT 文件与字节、混跑、ACG 子进程，以及第二至第五批专项回归：R02 / R07、R04 / R05 / R11、R06、R08 / R09 / R13 各 0 失败）。第六批专项 `m6_batch6_r12_yklib_format1_and_mixed_archive_rejection` 在 `yk_tests` 内两轮通过。**未运行 sanitizer。**
- **其他检查**：`xmake format-check`（124 文件）通过；`git diff --check` 无输出；`docs/adr/batch1` ~ `batch7` 零改动；冻结样本 `tests/fixtures/legacy_m6_v1/` 未改动（注意 `.gitignore` 忽略 `*.ykb` / `*.yklib`，提交时需 `git add -f legacypkg_v1_4.ykb legacypkg_fmt1.yklib`）。
- **性能对照**（`xmake build -j 2 yk_bench` + `tests/bench.ps1` 三进程中位数，ms，与上表 M6 数据同机对照）：普通负载重复检查 + 内联 `25.332 + 0.986`（原 `25.327`），128 引用实参重复 `40.938 + 0.170`（原 `40.693`），32 公开泛型重复 `23.489 + 0.118`（原 `22.783`）；
  峰值工作集 `27.9` ~ `30.3 MiB`（原 `27.86` ~ `28.99`）；VM 10 万轮 `math` / `call` / `alloc` 为 `1.954` / `5.075` / `8.547`（原 `1.856` / `4.998` / `8.055`，分配约慢 6%，来自实例描述符盖章与线程归属检查，未做进一步优化）；
  GC `1000` 对象 `0.0055 / 0.0075` 与 `0.0075 / 0.0078`，`10000` 对象 `0.0532 / 0.0695` 与 `0.0874 / 0.0979`，存活字节与堆块占用不变；Clang `230.361`、LLD `45.663`（外部工具耗时受环境影响，仅作参考）。
- **ABI / 格式迁移**：运行时 ABI `17 -> 18`（第二批，模块实例号）、`18 -> 19`（第五批，状态码返回与带载荷原生绑定）、`19 -> 20`（第六批，必需的 `.ykmeta` 映像元数据节）；`.ykb` 保持第一批的 `2.0`；`.yklib` 外层格式保持 `1`（格式 `2` 随 R10）；编译器 ABI `1`、开发热更新 ABI `1`、插件 ABI `7` 未变。
  宿主、标准库与全部 `.ykn` / `.ykb` / `.yklib` 须用当前工具链重建或重新打包，旧产物在执行前拒绝。
- **未决事项**：R10 未落地（原因与设计要点见第六批）；R12 余 `.yklib` 格式 `2`；ARM64 实机与 sanitizer 未运行；第三批 R04 / R05 与第五批 R13 的「修复前」一部分来自初审复现程序或代码审查（已在条目中注明）。未经独立复审，不关闭 M6、不封存 `batch8`、不宣称 ABI 冻结、不启动 M7。

### 第七批：实例身份、统一签名契约、热替换事务记录、门禁与 SDK、开发服务提交点（S01 ～ S08、N1）

- **协议升版**：运行时 ABI `20 -> 21`。`yk_native_handle_get` / `take` / `tag` 改为携带所属空间并返回 `YkStatus`（输出参数传回指针或标识）；
  `YkTypeDesc` 末尾新增成员路由表 `member_count` / `members`（`YkMemberEntry`），`YkRuntimeApi` 末尾新增 `member_enter` / `member_forward`，新增 `YkMemberKey`。`.ykb` `2.0 -> 2.1`：函数迁移种类字节的最高位标记按接收者路由的类成员，装载器继续接受 `2.0`；
  `.yklib` 外层格式仍为 `1`，只把内嵌 `.ykb` 可接受的最高次版本同步为 `1`。`bind.h` 的 `YK_NATIVE_HANDLE_GET` / `TAKE` 与 `bind.hpp` 的 `get_native_handle` / `take_native_handle` 随之改签名；`c_header_check.c` 与相关单测断言同步更新。
- **实例解析（S01，`ykrt/core/member_route.c`）**：编译器把本模块声明的类成员（含属性访问器与成员扩展，不含构造器、单例初始化、闭包入口、内建数组与下游嵌入的泛型方法特化）标为按接收者路由。AOT 成员入口的序言比较接收者描述符记录的实例号与当前实例号：同一映像的另一实例直接改用其实例号；其他映像或 VM 版本经对象类型描述符的成员表（以迁移主键哈希与调用签名哈希定位的统一参数帧入口）或 VM 钩子转入。
  VM 在 `CALL`、`CALL_IMPORT` 与外部进入 VM 的入口按接收者所属版本选择同一成员（再按版本转发折叠），接收者属于 AOT 实例时经其成员表转入。宿主的方法、属性与构造入口都经由这些入口，因而与脚本内调用一致；名义类型判定不受影响。
- **统一签名契约（S02 / S03，`ykrt/core/type_sig.c`、`ykrt/core/host_types.c`）**：跨界类型签名先解析为唯一规范形式的节点树（`Fn()->String?` 为返回可空的函数，`(Fn()->R)?` 为可空函数），ABI 布局、参数 / 返回值 / 字段 / 嵌套值 / 闭包签名的值核验、宿主函数签名合法性、宿主类型绑定的按值嵌入检查、跨空间值复制与复合值根描述符合成共用这棵树；
  值类型接收者与类接收者一样经同一核验。宿主类型绑定的登记表与双向核对移入 `host_types.c`：所属模块已装载时登记即核对（D1），失败不生效并保留原绑定；`bind.hpp` 在 C 层登记前先取得空间级映射上下文，返回状态码的入口把未登记类型映射等 `HostError` 转为状态码。
- **事务记录（S04 / S06 / S07，`ykrt/core/hot_swap_txn.c`）**：VM 进入候选视图前开启核心侧事务记录，提交或回滚时结束。事务内取得的显式句柄与一次性调用的隐式引用记录事务号，提交后转正，回滚后句柄永久失效（调用返回 `YK_ERR_DENIED`，仍可释放）、隐式引用撤销；一次性调用在解析成功后、执行前即登记隐式引用（D2、B8-7）。
  事务内销毁的复合值根摘下暂存、事务结束后释放，事务内的 GC 不物理释放不可达的退役版本，使撤销日志引用的值根、自有描述符与退役导入槽在事务内始终有效（S06）。候选视图同时把本批即将退役的旧版本的跨模块导入改指候选目标，被调函数已删除或签名不兼容时保留旧实现，回滚时随撤销日志恢复；旧代码访问新版本已删除的顶层变量或单例时 `panic` 并说明已被热替换删除（D3）。
- **门禁与 SDK（S05）**：全部公开入口先过门禁再查参数，被拒时不改写 `last_error`；显式根、NativeHandle、复合值根与调用句柄等对象级入口核对对象所属空间（NativeHandle 的头部指向所属空间内的描述符副本，常数时间核对，句柄对象布局不变）；宿主上下文、带载荷原生绑定与宿主闭包的 cleanup 统一在清理上下文中执行，期间修改类入口返回 `YK_ERR_DENIED`，只允许释放显式根、复合值根与调用句柄；
  Finalizer 中的分配、GC 与其他重入同样返回拒绝（此前为致命 `panic`）。`bind.h` 不再忽略 `yk_root_add` / `yk_root_remove` 的结果；
  `bind.hpp` 的 `Rooted` 构造失败抛出且保持为空，`Rooted` / `ValueRoot` / `FuncHandle` 增加返回状态的 `release()`，`Space` 增加 `destroy()`，析构路径释放失败时终止进程而不静默泄漏，`SpaceRef` 的设置入口与 `collect_gc` 返回状态码，`Space` 构造时注册标准原生失败即抛出。
- **开发服务（S08，`ykdev/dev_session.cpp`）**：开始执行替换即为提交点（D4）。提交成功后，若已发布的候选依据旧活跃代数编译，丢弃它并立即请求后台按最新源码与新版本重判；`poll` 发现最新请求的候选只是代数落后时同样请求重判。期间多次保存合并为最新一次，无需再次保存。
- **构建（N1）**：`yk_std_sources.hpp` 生成移入带 `build.fence` 的 phony 目标 `yk_std_sources`，见非阻塞事项 N1。
- **回归测试**：新增 `tests/host/batch7_*.cpp`（`host_tests --only-batch7 [gate|contract|txn|instance|dev]`，并入 `host_tests` 默认运行）与 `host_asan_txn`（S06 的 ASan 确定性复现，手动构建）。修复前结果来自用同一测试源码构建的基线 `747c386`（`build/b7-base/`，不在版本库中）；
  S05 因 C ABI 变化无法在基线上编译新测试，修复前取复审复现输出。旧测试中依赖缺陷的两处按语义改正而非放宽：第五批 R09 用例的 `Duo` 字段补 `public`（装载后登记非公开字段的 `struct` 现在按 D1 被拒绝），Finalizer 内分配的子进程用例从“进程以 panic 终止”改为断言分配、GC 与配置入口均被拒绝。

### 终验与交付（第七批）

均在同一最终代码上执行（工作树未提交）。

- **构建**：Windows x64 Release MD `xmake build -r -j 2` 全量重建通过；构建期 `ykrt_core` 符号隔离检查通过（零 `ykrt_vm` / `ykc` / `ykdev` 引用）；`c_header_check`（C11 `-Wpedantic -pedantic-errors`，以函数指针核对 ABI 21 的 NativeHandle 新签名）通过；
  AOT freestanding 头文件检查（`tests/c_aot_image_header_check.c`，`-ffreestanding -nostdlibinc -fno-builtin -Wall -Wextra -Werror`）在 x64 与 aarch64 目标下均通过。
- **全量测试**：`xmake test-all` 常规与 `YK_GC_STRESS=1` 两轮全部通过：M5 插件矩阵；`yk_tests` 单元 `119/119`、双模用例 `62/62`（VM + AOT 文件 / 字节）；`pure_aot_test`（纯 C11 宿主、纯 AOT）；
  `host_tests`（C++20 `bind.hpp`、VM / AOT 文件与字节、混跑、ACG 子进程、`@External`、`@Align`，第二至第五批专项回归各 0 失败，第七批 gate / contract / txn / instance / dev 各 0 失败）。
- **S06 ASan**：`xmake build host_asan_txn` 后运行（`PATH` 需包含 LLVM 的 `lib/clang/<版本>/lib/windows`），两场景无报告、0 失败。**常规测试未在 sanitizer 下运行。**
- **复现程序**：`build/recheck-78ae/` 的复现程序均按当前库重编重跑。包含 `probe.cpp` 的程序因 NativeHandle 签名变化无法直接编译，适配副本（仅改 get / take 调用与产物路径）、当前工具链重建的 `.ykb` / `.ykn` 与新日志放在 `build/recheck-78ae/abi21/`，原文件与原日志未改动。
  结果：retry 四种组合中 `viaInterface` / `viaClass` / `hostMethod` / `hostProp` 均 `panic`（`3`）；nullable 两种形态 `receive=0:1`；
  probe 的 rollback 段失败后无关补丁成功（`0`），panicCall 段改返回类型被拒（`7`），overlap 段 C 在下一次 `poll` 自动应用（代数 `3`），threadGate 段跨空间登记根被拒（`1`）、非所属线程 `take` 被拒（`7`）且所属线程仍持有资源；contracts 装载后登记错位描述符被拒（`4`），值类型接收者的方法与 getter 拒绝伪装闭包；route 不兼容场景为 `12` / `12` / `13`；
  more 连续 500 次替换仍为 `63 / 6144 / 0`，跨线程构造 `Rooted` 抛出且不显示有效，cleanup 中 `setExternal` 被拒（`7`）；reentry 回滚后与再次声明 `extra()` 后句柄调用均被拒（`7`），工作线程空补丁被拒（`7`）且 `last_error` 不变；semantics 源码与归档四行均为 `122222`。mix（S09）仍能把两次构建混装成 `42` / `99`，属第八批范围，本批未处理。
- **其他检查**：`xmake format-check`（140 文件）通过；`git diff --check` 无输出；`docs/adr/` 零改动；冻结样本 `tests/fixtures/legacy_m6_v1/` 未改动。终验之后把 `docs/proj/m6.md` 与 3 个新增源文件的 CRLF 行尾规整为 LF（内容不变），随后增量构建、`format-check` 与 gate / contract 回归复跑通过。
- **ARM64**：同一最终源码同步到 `build/` 下的干净副本，`xmake f -p windows -a arm64 -m release` 后整体交叉构建通过：`ykrt_core`（含 ARM64 回调汇编入口与符号隔离检查）、`ykrt_vm`、`ykc`、`ykdev`、`ykimage_support_arm64.obj`、`yani.exe` / `yani-host.exe` 以及此前无法编译的测试程序 `yk_tests.exe`，
  产物均为 Aarch64 PE（N1 已修复）。x64 `yani` 交叉生成的 ARM64 `.ykn` 为 Aarch64 PE，`.ykmeta` 记录 ABI 21。**ARM64 未实机运行。**

- **性能对照（N3）**：见非阻塞事项 N3。
- **ABI / 格式迁移**：运行时 ABI `20 -> 21`；`.ykb` `2.0 -> 2.1`（装载器继续接受 `2.0`）；`.yklib` 外层格式保持 `1`，内嵌 `.ykb` 可接受的最高次版本同步为 `1`；编译器 ABI `1`、开发热更新 ABI `1`、插件 ABI `7` 未变。宿主与全部 `.ykn` 须用当前工具链重建，ABI 20 及更早的映像在执行前拒绝。
- **未决事项**：S09、R10 与 `.yklib` 格式 `2` 属第八批，未处理；ARM64 未实机运行；常规测试未在 sanitizer 下运行（只有 S06 的 ASan 目标）；S05 的「修复前」取自复审复现在基线库上的输出。未经独立复审，不关闭 M6、不封存 `batch8`、不宣称 ABI 冻结、不启动 M7；未提交 Git。

### 第七批续修：执行资格、构造边界、表示契约、执行视图与跨界准入（T01 ～ T05、D9 ～ D12、D4）

以 `572d7a0` 的裁决为依据、`91fabbd` 为代码基线。先把已知反例与判定表写成正式回归并在基线上记录失败，再改实现；与 D9 ～ D12 矛盾的旧断言改为新语义，没有删除或放宽。主人对两处语义空白的裁决已补入 LANG：构造失败的对象可用类未覆盖的默认 `toString` / `hashCode` / `equals`（§4.4）；失败来源的 `data class` 生成成员按成员 `panic`（§4.1）。

- **执行资格（D9）**：删除按接收者在实例之间改道的整套机制（`member_route.c`、`YkMemberEntry` / `YkMemberKey`、类型描述符成员表、`member_enter` / `member_forward`、`.ykb` 的接收者路由标记、VM 的成员查找与 `call_member` 钩子、AOT 成员表与序言转发）。对象头在 GC 标记位之外新增构造失败与来源失败两个状态位，`YkTypeDesc` 记录声明模块。
  `ykc` 在成员入口（含自定义访问器、成员扩展、接口默认方法与 `data class` 生成成员）、`inline` 成员展开点（接收者与实参求值之后）与类对象字段访问处生成守卫，VM 的 `OBJ_GUARD` 与 AOT 内联判断读同一组位；没有自定义访问器的属性与宿主属性入口按字段处理。只在同一帧内已核验的引用、构造中的自身对象与从不经构造调用分配的内部类上省略检查。闭包按创建它的 AOT 实例或 VM 版本是否失败判定。
  失败装载按“描述符属于失败实例且声明于该模块”置位，下游特化的上游泛型类型不受影响；失败候选按热替换事务期间的出生标记与本批模块声明置位，后续成功替换不复活。
- **构造边界（D12）**：类构造函数在分配或委托构造返回后把对象登记到空间构造栈，正常返回时撤下；`panic` 回卷越过登记时置构造失败位。构造栈中的对象同时是 GC 根。修复次构造函数体 `this.x = ...` 把 `this` 定到首个参数的编译器缺陷（此前 VM 产生非法字节码、AOT 无法编译）。
- **表示契约（D11）**：新增 `type_rep.c`，按 `TypeId` 登记名义类型的表示哈希。哈希复用结构布局指纹，并入种类与实现的接口集合，普通方法体不参与；只登记本模块声明或实例化的类型，按分派拆出的泛型实例由共享实例代表。冷装载（AOT 与 VM）在静态预检后暂存、进入初始化前确定，热替换在整批预检中暂存、进入候选初始化前确定；仅预检失败时丢弃暂存，此后的失败不撤销。登记只存哈希与名称副本，不保活映像或版本。
  AOT 映像的 `YkModuleDesc` 新增表示表，`.ykb` 类型尾段新增声明模块与表示哈希。
- **执行视图（T04、D3）**：VM 转发表本身就是视图：已转发版本中没有目标的顶层变量或单例即为已删除，候选初始化期间与提交后同样 `panic`，不再回退旧存储；动态分派进入 VM 版本时与直接调用一样按转发解析。
- **跨界契约（D10、T05）**：`type_sig.c` 新增按流向递归的签名准入（函数参数反转流向，可空、按值字段与返回值保持流向）；任一类型实参被擦除或无法由宿主一侧证明时，该实例只允许脚本流向宿主。值核验改为证明不了就拒绝：值类型实参的数组与标准库泛型实例按运行时身份精确核对（`List<Int>` 按接口身份），删除空容器放行、只查对象种类、布局解析失败放行与嵌套位置未装载放行等分支；含非公开引用字段的 `struct` 不能由宿主流向脚本。
  准入接入宿主调用解析与一次性调用、闭包调用、宿主闭包创建、原生绑定、`@Native val` 提供、构造、方法与属性读写；`@Native` 声明的静态违反由编译器拒绝。
- **开发服务（D4）**：保存、编译完成、发布、提交、回滚与宿主绕开会话的替换共用一次收敛判定（最新保存摘要、活跃代数与已交付结果），删除按请求序号与“上次尝试哈希”分散判断的旧逻辑；显式保存即使内容相同也重新得到结果。新增仅供测试的静止等待接口用于确定性与固定种子随机交错测试。
- **产物与 ABI**：运行时 ABI `21 -> 22`（对象状态位、`YkTypeDesc.decl_module`、`YkModuleDesc` 表示表、运行时函数表的构造边界与守卫入口，删除成员路由项）；`.ykb` `2.1 -> 3.0`（对象守卫与构造边界指令、诊断标签常量、类型尾段新增两项，删除路由标记），装载器只接受 `3.x`；`.yklib` 外层格式保持 `1`，内嵌 `.ykb` 可接受的最高次版本同步为 `0`。
  真实旧产物冻结在 `tests/fixtures/legacy_m6_b7/`：`retry_v2_0.ykb` 取自 `build/recheck-78ae/retry.ykb/retry.ykb`（第二至六批生成），`retry_v2_1.ykb` 与 `retry_abi21_x64.ykn` 由 `91fabbd` 生成端在修改前构建，来源、SHA-256 与重建命令见该目录 `README.md`。
  `.gitignore` 忽略 `*.ykb`，提交时须 `git add -f`（同 N2）。
- **常驻 ASan**：新增 `host_tests_asan`（整套 `host_tests`，运行时、VM 与开发服务插桩），`xmake test-all` 在常规与 `YK_GC_STRESS=1` 之后构建并运行它。首次运行发现并修复两处既有缺陷：AOT 入口包装按结构体大小复制参数帧，越界读取宿主紧密排列参数帧的尾部填充；热替换因存活实例拒绝时先释放判定计划再读取其中字段。
- **回归**：新增 `tests/host/batch7r_*.cpp`（`host_tests --only-batch7r [eligibility|ctor|rep|view|sig|artifact|dev]`，并入默认运行）；`batch7_instance_tests.cpp` 与 M6.2b 回滚用例的旧成功断言按 D9 改为 `panic`；
  `test_m6.cpp` 的版本断言、版本矩阵与合成 `.ykb` 按 `3.0` 更新并补新指令的结构校验负例；头文件检查补 ABI 22 实体。M6.5 开发服务用例的等待上限由 5 秒放宽到 60 秒（ASan 下批量重编超过 5 秒；等待在完成时立即返回，不改变断言）。

### 终验与交付（第七批续修）

均在同一最终代码上执行（工作树未提交）。

- **构建**：Windows x64 Release MD `xmake build -r -j 4` 全量重建通过，构建期 `ykrt_core` 符号隔离检查通过（零 `ykrt_vm` / `ykc` / `ykdev` 引用）。`c_header_check`（含 ABI 22 新增实体）在 C11 `-Wpedantic -pedantic-errors` 下通过；
  AOT freestanding 头文件检查（`-ffreestanding -nostdlibinc -fno-builtin -Wall -Wextra -Werror`）在 x64 与 aarch64 目标下通过。
- **全量测试**：`xmake test-all` 一次运行内依次通过常规、`YK_GC_STRESS=1` 与 AddressSanitizer 三种模式：M5 插件矩阵；`yk_tests` 单元 `119/119`、双模用例 `62/62`（VM + AOT 文件 / 字节）；`pure_aot_test`（纯 C11 宿主、纯 AOT）；
  `host_tests`（C++20 `bind.hpp`、VM / AOT 文件与字节、混跑、ACG 子进程、`@External`、`@Align`，第二至第五批与第七批专项各 0 失败，续修 `eligibility` / `ctor` / `rep` / `view` / `sig` / `artifact` / `dev` 各 0 失败）；`host_tests_asan` 整套 0 报告、0 失败。
- **复现程序**：原文件、原产物与原日志未改动。`build/review-b7/` 的四个原程序原样重编（二进制在 `abi22/orig-bin/`）后，其 ABI 21 / `.ykb 2.x` 产物在执行前被拒绝（`args`、`modes`、`review` 的装载返回 `5` 并提示重建，`member` 用内存编译不受影响，得 `12` / `9` / `9`）。
  适配副本与当前工具链重建的产物、日志放在 `build/review-b7/abi22/` 与 `build/recheck-78ae/abi22/`（只改探针包含路径与产物路径，`review` 的 `2.0` 段改为记录拒绝后继续），常规与 `YK_GC_STRESS=1` 结果一致：`modes` 9 种组合成员均 `panic`、扩展函数 `42`；`member` `12` / `9` / `9`；
  `review` 的 `2.0` 产物在头部拒绝，删除状态两种写法替换失败（`3`）且回滚后读到 `19`，`refs(Array<String>)`、`fnarr` 与 `String` 冒充 `List<Int>` 均拒绝、函数体零执行，开发服务的回退在第 3 代自动生效；`args` 计数 `1`（原程序期望 `2` 早于 D10，见 T05）；`noop` 在第 3 代应用回退；`destroy` 两种 cleanup 均返回 `0`；
  `retry` 四种组合的 `viaInterface` / `viaClass` / `hostMethod` / `hostProp` 均由成员守卫 `panic`；`nullable` 为 `receive=0:1`；`probe` 的 rollback、panicCall（`7`）、overlap（第 `3` 代）、threadGate（`1` / `7`）与第七批记录一致；`contracts`、`reentry` 不变；
  `route` 为 `12` / `12` / `13`；`more` 500 次替换为 `63 / 6144 / 0`；`semantics` 源码与归档四行均为 `122222`；`mix`（S09）仍为 `42` / `99`，属第八批。
- **真实旧产物**：`tests/fixtures/legacy_m6_b7/` 的 `2.0`、`2.1` 在冷装载（文件、字节）与热替换中拒绝，ABI 21 `.ykn` 在初始化前拒绝；`tests/fixtures/legacy_m6_v1/` 未改动且其拒绝用例通过。
- **其他检查**：`xmake format-check`（149 文件）通过；`git diff --check` 无输出；`docs/adr/` 零改动。
- **ARM64**：Release 配置下以 `xmake f -p windows -a arm64` 对同一最终源码整体交叉构建通过（含 ARM64 回调汇编入口与符号隔离检查），`yani.exe`、`yani-host.exe`、`yk_tests.exe` 为 Aarch64 PE；x64 `yani` 交叉生成的 ARM64 `.ykn` 为 Aarch64 PE，`.ykmeta` 记录 ABI 22。
  构建后已恢复 x64 配置并确认产物为最新。**ARM64 未实机运行。**
- **性能对照（N3）**：经主人同意本轮跳过。基线缺少本轮修复的检查，与之比较意义不大；正确性确认后再单独开展性能工作。
- **ABI / 格式迁移**：运行时 ABI `21 -> 22`；`.ykb` `2.1 -> 3.0`（拒绝 `2.x`）；`.yklib` 外层格式保持 `1`，内嵌 `.ykb` 可接受的最高次版本同步为 `0`；编译器 ABI `1`、开发热更新 ABI `1`、插件 ABI `7` 未变。宿主、标准库与全部 `.ykn` / `.ykb` / `.yklib` 须用当前工具链重建或重新打包。
- **未决事项**：S09、R10 与 `.yklib` 格式 `2` 属第八批，未处理；ARM64 未实机运行；N3 本轮跳过；新增的开发服务交错测试未在基线上运行；冻结样本 `retry_v2_0.ykb`、`retry_v2_1.ykb` 被 `.gitignore` 忽略，提交时需 `git add -f`。未经独立复审，不关闭 M6、不封存 `batch8`、不宣称 ABI 冻结、不启动 M7；未提交 Git。

### 第七批契约收敛（U01、U02）与产物升版

以 `3ee44d0` 为代码基线、`0955ef7` 为文档基线，只处理第四轮独立复审检出的 U01（共享表示抹平逻辑类型契约）与 U02（装载前登记与跨界准入不一致），不改动 U03～U05 既有修复，不开第八批，未提交 Git。

- **U01 逻辑类型契约与泛型声明/使用位置区分（D11、D3、B8-12）**：
  - 根因：`lowering.cpp` 的 `buildTypeKey` 与 `computeMigLayoutHash` 先执行 `canonicalOf(tid)` 再取键/记忆化，使共享泛型视图 `List<String>` / `List<Item>` / `List<AnyRef>` 塌缩为 `std.List$AnyRef`；`isBuiltinArray` 误读 `ti.elemType` 而非 `builtinArrayElemType(tid)`；
    `tm.repHash` 仅哈希擦除后的 `interfaceTypeHashes`；`typechecker_modules.cpp` 的 `computeTypeLayoutHashImpl` 同样依赖擦除后的 `canonicalTypeSigString`。
    此外 `lowering.cpp:6055` 将 `isLocal == true` 的 `YkBox`（`varbox`）与 `__Sam_`（`sam`）误覆盖为 `migKind = 6`（`LOCAL_NOMINAL`），导致仅改变 `var` 捕获类型时触发虚假分派描述符冲突。
  - 方案：`TypeInfo` 新增 `genericDeclMangle`（不再靠 `find('$')` 解析私有文件标签或嵌套名）与 `genericIdentityErased`（覆盖共享与 split 实例）；`TypeTable::logicalTypeKey` 成为统一的逻辑类型键格式化入口（支持 `varbox:` / `sam:` / `anon` / `closure_env` / `local` 回调覆盖且递归传递，保留可空、函数、
    `InlineArray`、`RawArray`、`Range`、`builtinArrayElemType` 与全部泛型实参）。
  - 声明与使用位置区分：`HirModule::GenericDeclLogicalKeys` 由 `TypeChecker::buildGenericDeclLogicalKeys` 只读解析泛型声明 AST（含 `typealias` 展开与环守卫，不改写 `m_types`），将被擦除类型参数槽编码为 `#param:<i>`，
    并将未擦除值类型实参（如 `std.Iterator<Pair<Int, String>>` 中的 `Pair`）内嵌的擦除槽递归归一为 `#erased`，使用位置（非泛型类型字段、顶层变量、闭包环境、调用/虚槽签名）仍保留完整逻辑类型。`split` 泛型实例仅在全部字段有声明键时输出 `repHash`。
  - 同步：`computeTypeLayoutHashImpl`、`computeMigLayoutHash`（按 `tid` 记忆化与环守卫）与 `tm.repHash` 均消费同一逻辑键与 `GenericDeclLogicalKeys`（`computeMigLayoutHash` 与 `tm.repHash` 同时纳入逻辑实现接口集合）；`fn.sigHash` 物理参数布局哈希改取 `m_types.canonicalOf(p.type)`，
    避免 `SharedBox<String>` 与 `SharedBox<AnyRef>` 跨模块 `sigHash` 失配。
  - 修复 `lowering.cpp:6052` 跳过 `varBoxValueTypes` 与 `samWrapperIfaceTypes`，保持 `migKind = 2 / 3`。
- **U02 三态准入与待核对契约（D1、D10、B8-3、B8-4、B8-7）**：
  - 根因：`type_sig.c` 的 `sig_admit_node` 无 `YkContractScope` 且仅返回二态；`std.List<Point>` 在 `Point` 模块装载前被误判为擦除类型，而 `mt == NULL` 的直接名义类型被无条件放行；`ARRAY`/`GENERIC` 在 `HOST_TO_SCRIPT` 方向未递归检查值类型实参内部字段（`List<Wrap>`、`Array<Wrap>`）；
    `space.c` 的 `yk_space_provide_construct` 未在登记时对所有实参签名做流向准入（允许 `null` 的 `List<String>?` 绕过）；`ykrt_find_type_contract_in_space_or_loading` 在 `loading_types == NULL && loading_type_count == 0` 时错误回退旧活跃版本。
  - 方案：`type_sig.h` 新增内部三态 `YkAdmitResult`（`YK_ADMIT_ALLOW` / `YK_ADMIT_PENDING` / `YK_ADMIT_REJECT`，无新增公开状态码），合并格 `REJECT > PENDING > ALLOW`。仅当 `allow_pending != 0 && scope == NULL` 且所属模块尚未装载时返回 `PENDING`；
    已知擦除或非法签名立即 `REJECT` 且不被同批 `PENDING` 掩盖。`ARRAY`/`GENERIC` 在 `HOST_TO_SCRIPT` 方向递归检查值类型元素字段（`typechecker_modules.cpp` 的 `nativeFlowViolation` 同步对齐）。`sig_validate_instance` 仅在 `ALLOW_UNLOADED` 且结果为 `PENDING` 时延后核验。
  - 入口一致：`bind_native_common`、`yk_space_provide_val`、`yk_space_provide_ref` 与 `yk_space_provide_construct`（预检全部 `VALUE`/`REF`/`UTF8_STR` 实参，含 `null`）使用 `scope = NULL, allow_pending = 1`；
    `ykrt_space_validate_native_val_slot`（覆盖全部三种提供形态及延迟构造全部参数签名）与 `ykrt_space_validate_and_bind_host_contracts` 在有效 `&scope` 下以 `allow_pending = 0` 执行；运行时入口维持严格 `scope = NULL, allow_pending = 0`。修复 `space.c:942` 在 `loading_mod` 匹配时不再回退活跃版本。
- **常驻回归与基线失败**：
  - 在修改生产代码前，将 U01 与 U02 正反对照并入 `tests/host/batch7r_rep_tests.cpp`（VM/AOT 文件/AOT 字节/跨模式保活与 GC 失败重装、预检失败不留约束、可空/函数/InlineArray/枚举负载/泛型接口/`PairBox` 参数交换/`ListBox` 具象化/跨模块 `Box<String>`+`Box<Item>` 共存与 `Holder` 改型、
    直接替换与 `ykdev` 对照类字段/顶层变量/普通捕获/兼容捕获/`varbox` 捕获与 D3）和 `tests/host/batch7r_sig_tests.cpp`（`List<Wrap>`/`Array<Wrap>`/反转回调/`List<Packet>` 编译期准入、延迟构造 `null List<String>?` 三模式、`pending` 不掩盖 `reject`、`Wrap` 延迟拒绝、
    C11 与 C++20 `List<Point>` 装载前绑定并实际返回传入及错误重绑保原绑定/映射、宿主布局错配与 `class`/缺失类型预检拒绝、`loading_type_count == 0` 移除末个 `public` 类型不借用旧版本、空 `Array<Wrap>` 签名拒绝）。
  - 在未改实现的 `3ee44d0` 库上确认失败（U01 逻辑重装全放行且 `isString=1`、闭包 `tag=2` 读旧捕获；U02 延迟 `null List<String>?` 执行构造得 `42`、`pending` 未拦非法参数、`List<Point>` 装载前绑定误报擦除）。
  - 施工后两套增补回归分别还捕获了 `YkBox` 被覆盖为 `migKind=6`、`std.Iterator<Pair<Int, String>>` 嵌套值类型擦除槽冲突，以及 `SharedBox<String>` 跨模块 `sigHash` 失配三处真实问题，均已在源头修复。
- **ABI 与产物迁移（B8-11）**：
  - 修改生成端前已从 `3ee44d0` 基线保存真实样本于 `tests/fixtures/legacy_m6_b7r/`（`logical_v1.yk`、`logical_v2.yk`、`logical_v1_v3_0.ykb`、`logical_v2_v3_0.ykb`、`logical_v1_abi22_x64.ykn`、`logical_v2_abi22_x64.ykn` 及 `README.md`；
    未覆盖 `legacy_m6_v1/` 与 `legacy_m6_b7/`）。`*.ykb` 被 `.gitignore` 忽略，提交时需 `git add -f`。
  - 因旧 `.ykb 3.0` 与 ABI 22 `.ykn` 内嵌擦除后的 `rep_hash`/迁移元数据且无法证明等价，将运行时 ABI 由 `22` 升至 `23`、`.ykb` 由 `3.0` 升至 `4.0`；编译器 ABI `1`、开发热更新 ABI `1`、插件 ABI `7` 与 `.yklib` 外层格式 `1` 保持不变。
    `batch7r_artifact_tests.cpp` 新增旧 `3.0` / ABI 22 冷装载（文件/字节）与热替换拒绝断言；`tests/c_header_check.c` 与 `tests/unit/test_m6.cpp` 同步更新版本断言。
- **最终复验（同一最终源码，Windows x64 Release）**：
  - `xmake build -r -j 4`：通过，`ykrt_core` 符号隔离检查通过；`llvm-nm` 检查 `ykrt_vm.lib` 对 `ykc`/`ykdev` 未定义引用为 `0`。
  - `xmake test-all`：常规、`YK_GC_STRESS=1` 与 `host_tests_asan` 三模式全部通过（退出码 `0`）：M5 插件矩阵双模式通过；`yk_tests` 双模式 `unit 119/119`、`cases 62/62`（VM + AOT 文件/字节）；`pure_aot_test` 双模式通过；`host_tests` 常规、
    `YK_GC_STRESS=1` 与 `host_tests_asan` 三模式下 `batch7r` 七组（`eligibility` / `ctor` / `rep` / `view` / `sig` / `artifact` / `dev`）均为 `0` 失败。注：`host_tests_asan` 仅插桩 `ykrt_core`、`ykrt_vm`、`ykdev` 与 `tests/host`，不含 `ykc.lib`。
  - 格式与差异：`xmake format-check`（149 文件）通过，`git diff --check` 无输出。
  - 独立探针复验（原件 `build/review-b7r/` 未改动，副本置于 `build/b7r-recheck/probe.cpp` 重编运行）：`logical vm/aot` 均 `reload=4 read=2`；`rep` 改型全 `4`、原类型 `0`；`hot/dev 0/1` 拒绝且原因一致（`isString=1 tag=0`）；`hot/dev 2` 允许且旧闭包 `tag=1 isString=1`；
    `deferred vm/aot` 均 `plan=1 load=2`；`contracts` 装载前 `bind=0`、`load=0`、`List<Point>` `status=0 size=1`；`disk`、`sig`、`ctor`、`alias` 保持通过。
  - ARM64 交叉构建：Release 配置下 `xmake f -p windows -a arm64` 全量构建通过（`ARM64_BUILD_EXIT=0`），已恢复 x64 配置；**ARM64 真机未实跑**。x64 与 `aarch64` freestanding 头文件检查及 `c_header_check` 均通过。
  - **未验证 / 待办**：ARM64 真机未实跑；N3 性能对照继续跳过；第八批（R10、S09、`.yklib` 格式 `2`）未开始。停在这里等待独立复审，未关闭 M6、未封存 `batch8`、未提交 Git。

### 第八轮整改：V01 泛型声明契约、热替换 B（B8-14）、ABI 24 / `.ykb 5.0` 与 N3 性能复核

以 `8386214`（实现与检查点 `0399ea6` 相同）为基线，只处理新 M6 规格范围内的 V01 修复、热替换 B 迁移、产物升版、测试迁移与 N3 性能复核，未开启 M6ex（R10、S09、`.yklib` 格式 `2`），保留 `.yklib` 格式 `1` 实验路径与历史冻结样本，未提交 Git。

- **V01 根因与修复（任务 A）**：
  - 共同根因：原 `buildGenericDeclLogicalKeys` 在类型检查后用平行 AST 遍历器拼装声明证据，丢失推断字段类型（A1），并以 `depth > 32` 的 `<depth>` 占位符截断深层别名链（A3）；`lowering.cpp` 的 `splitWithDeclKeys` 对含推断字段的拆分实例直接跳过表示登记（A2）；共享泛型视图 `T<String, Item>` 在 `inferUntypedMemberProperties` 完成前复制了 `INVALID_TYPE_ID`，导致 `Carrier.t.x` 直接读取出现 `invalid HIR`。
  - 修复方案：在 `ykc/frontend/typechecker_modules.cpp` 以隔离缓存的 `DeclKeyTrialCtx`（`$decl_tp_<i>` 占位类型，含接口约束占位绑定与完整 `instantiateGenericType` + `inferOneTypeUntypedProperties`）取代平行 AST 分析器，去除 `<depth>` / `<invalid>` 等价占位；`inferOneTypeUntypedProperties` 将新推断字段类型回写到已存在的共享视图拷贝（修复 `Carrier.t.x`）；`GenericDeclLogicalKeys` 用 `needsInstanceRepKey` / `complete` 替代 `hasUnannotatedField`，`lowering.cpp` 对全部拆分实例登记表示 evidence 并在字段真实依赖具体实参时附加 `rep-inst:` 实例键（`c11_emitter.cpp`、`ykb_loader.c` 同步输出/校验 `inst_rep_*` 三元组）。
  - 验证：`batch7r rep`（含五审 A1/A2/A3、`Carrier.t.x`、深层与循环别名、VM/AOT/跨模式、保活与 GC）在常规、`YK_GC_STRESS=1` 与 ASan 三模式下均为 `0` 失败；新增 `hotswap_b_tests.cpp` 验证 `Split<String>` 与 `Split<Item>` 推断字段因重载不同可合法共存且修改其一被拒绝。
- **热替换 B（B8-14 / LANG §10）与死路径清理（任务 B）**：
  - `.ykb 5.0` 与语义元数据：`include/yaniko/runtime.h` 升至 `YK_RUNTIME_ABI_VERSION = 24`、`YK_BYTECODE_MAJOR_VERSION = 5`（Compiler/Dev/Plugin ABI 与 `.yklib` 格式 `1` 保持不变）。类型条目新增 `inst_rep_*`、`mig_self_body_hash`、`mig_outer_body_hash`；函数条目新增 `mig_flags`（`IS_IMPORTED` / `IS_PRELUDE`）、`mig_owner_type_idx`、`mig_self_body_hash`、`mig_outer_body_hash`。
  - 捕获与体哈希：前端 `HirCaptureIdentity` 记录捕获来源（`local`/`param`/`this`）、`shadowRank`、`val`/`varbox` 与逻辑/存储类型；`lowering.cpp` 将 `witnessSlots` 并入 `migCallSigHash` / `migVSlotSigHash`，并以语义捕获桶 + alpha 归一化局部编号（`BodyAlphaCtx`）+ `forBodyHash`（屏蔽 `__Env_N`、`anon$N` 与局部类型编号）计算 `mig_self_body_hash` / `mig_outer_body_hash`。
  - 静态预检与旧 D3 移除：重写 `ykrt/vm/vm_compat.c`，删除 `LIVE_DELETED_IFACE`/`LIVE_DELETED_TYPE`/`LIVE_SPLIT_DESC`、`live_checks`、`YkVmForward`、`global_fwd`/`singleton_fwd`/`func_fwd`、`retired_imports` 与旧体/删除状态回退路径；所有既有声明（含私有函数、未持有句柄、未初始化单例、局部类型/函数、匿名对象/Lambda、SAM、函数引用）、`val`/`var` 种类、见证槽、接口集合与槽位顺序、捕获来源/遮蔽/方式及同桶歧义（`old_count == 1 && new_count != 1` 或多条目计数/外层哈希/有序自身哈希不一致）均在候选初始化前整批拒绝。直接 VM 与 `ykdev` 共用 `ykvm_compat_build_plan`，保留候选视图、回滚日志、D1/D2/D4/D9～D12、失败来源永久失效与退役版本 GC 回收。
  - 修复过程捕获的两处真实缺陷：无关函数新增局部变量导致 `LocalRef` 模块全局编号漂移、以及 `finishBodyHash` 在 `typeMigrationMetas[envCanon]` 填表前执行导致 `__Env_N` 编号泄漏进无关函数的 `mig_outer_body_hash` / `mig_self_body_hash`，均已在 `lowering.cpp` 源头修复。
- **冻结旧产物（B8-11）**：
  - 改动生成端前，由基线 `8386214` 真实编译并冻结 `tests/fixtures/legacy_m6_b8/`（`inferred_v1/v2` 与 `split_v1/v2` 的源码、`.ykb 4.0` 与 ABI 23 `.ykn` 共 12 文件及 `README.md`）。`*.ykb` 被 `.gitignore` 忽略，提交时需 `git add -f`。旧三个冻结目录 `legacy_m6_v1/`、`legacy_m6_b7/`、`legacy_m6_b7r/` 保持不变。
- **测试迁移与新增矩阵**：
  - 迁移并保留输入：`batch2_instance_tests.cpp`、`batch7_txn_tests.cpp`、`batch7_txn_scenarios.hpp`、`batch7_dev_tests.cpp`、`batch7r_eligibility_tests.cpp`、`batch7r_rep_tests.cpp`、`batch7r_view_tests.cpp`、`batch7r_artifact_tests.cpp`、`batch7r_dev_tests.cpp`、`host_tests.cpp`（`hs_ui` 保留 `mutateV1State`、`mm_lib`/`mm_app` 拆分新增正例与批量改签负例、`hr_r01` 与 `r03_hs` 拆分为改签拒绝负例与兼容新增正例；`hr_r01` 的 `bcV2Internal` 恢复校验 `ykrt_host_verify_hot_swap_contracts` 返回 `YK_ERR_DENIED`）、`tests/unit/test_m6.cpp`（`.ykb 5.0` 断言与合成构建器）、`tests/c_header_check.c`。
  - 新增常驻回归：`tests/host/hotswap_b_tests.cpp`（`host_tests --only-hotswap-b`，覆盖 B2 正例、B3 13 类静态拒绝、B4 9 类匿名/捕获歧义与遮蔽场景、`rep-inst:` 共存与改型拒绝，以及直接 VM 与 `ykdev` 英文原因同源一致、候选零初始化、代数不变与合法编辑恢复）。
- **验证结果（Windows x64 Release，同一最终源码）**：
  - 格式与差异：`xmake format-check`（150 文件）通过，`git diff --check` 无输出；`docs/adr/`、`docs/LANG.md`、`docs/proj/m6/reviews.md` 零改动。
  - 构建：`xmake build -r -j 4` 并发编译 4 个大型前端文件时触发宿主机虚拟内存不足（剩余仅约 1.9 GB），改用 `xmake build -j 2` 完成全量构建并通过 `ykrt_core` 符号隔离检查。
  - 头文件与符号隔离：严格 C11 `-Wall -Wextra -Werror -Wpedantic -pedantic-errors` 检查 `tests/c_header_check.c` 通过；x64 与 `aarch64` freestanding `-nostdlibinc -fno-builtin -Wall -Wextra -Werror` 检查 `tests/c_aot_image_header_check.c` 通过；`llvm-nm` 检查 `ykrt_core.lib` 零 `ykrt_vm`/`ykc`/`ykdev` 引用、`ykrt_vm.lib` 零 `ykc`/`ykdev` 引用。
  - 回归矩阵：M5 插件矩阵（常规 + `YK_GC_STRESS=1`）通过；`yk_tests`（常规 + `YK_GC_STRESS=1`）均 `unit 119/119`、`cases 62/62`（注：首次在 `xmake test-all` 内运行 `yk_tests` 时 `binary_utf8_and_comparable.c` 因宿主机虚拟内存仅 ~1.9 GB 在 `clang` `slp-vectorizer` OOM，随后独立重跑两轮全绿）；`pure_aot_test`（常规 + `YK_GC_STRESS=1`）通过；`host_tests`（常规 + `YK_GC_STRESS=1`）全绿，含 `batch2`、`batch3`、`batch4`、`batch5`、`batch7`、`batch7r` 七组与 `hotswap-b` 全 `0` 失败、C11/C++20 双宿主、混跑与 ACG 子进程。
  - ASan：`host_tests_asan` 构建通过，单进程运行至 `batch7r rep` 处因 Windows 提交上限（`error code 1455`，可用虚拟内存约 `1.75 GB`）中止且此前零报告；随后分进程执行 `batch7r rep/view/sig/artifact/dev` 与 `hotswap-b` 全部退出码 `0`、零 ASan 报告（插桩范围仍为 `ykrt_core`、`ykrt_vm`、`ykdev` 与 `tests/host`，不含 `ykc.lib`）。
  - ARM64 交叉构建：x64 `yani.exe` 交叉生成 ARM64 `.ykn`（`0xAA64`）；Release ARM64 目标构建 `ykrt_core`、`ykrt_vm`、`ykimage_support`、`ykc`、`ykdev`、`yani`、`yani_host`、`c_header_check`、`c_aot_image_header_check` 全部通过（`yani.exe` / `yani-host.exe` 均为 `0xAA64`），验证后已恢复 x64 Release 配置。**ARM64 真机未验证。**
- **N3 性能复核（`tests/bench.ps1`，Windows x64 Release，连续两轮各 3 进程中位数，ms）**：

| 指标 | 初版基线 | 第七批前 / 检查点参考 | 本轮 Run 1 | 本轮 Run 2 | 说明 |
| --- | ---: | ---: | ---: | ---: | --- |
| VM `math` (100k) | 1.856 | 1.965 | 1.955 | 1.958 | 持平 |
| VM `call` (100k) | 4.998 | 5.142 | 4.946 | 4.933 | 持平略快 |
| VM `alloc` (100k) | 8.055 | 8.294 | 9.561 | 9.576 | 较检查点约 +1.27 ms（~12.7 ns/alloc，两轮稳定；本轮未改 `ykrt/core/`） |
| GC `10000` (80% 活, 50% Wrapper) | 0.0875 | 0.0980 | 0.0868 | 0.0942 | 持平，存活/堆字节不变（`320000` / `426352`） |
| 编译 `warm-check` | 25.327 | 25.35 | 32.267 | 32.254 | 约 +6.9 ms，主要来自 `warm-contract` 的 `DeclKeyTrialCtx` |
| 编译 `warm-contract` | 0.446 | — | 8.211 | 8.095 | +7.7 ms，每模块合同定稿实例化隔离占位泛型视图 |
| 编译 `scale128-warm-check` | 40.693 | 41.02 | 55.642 | 56.460 | +15.4 ms（`scale128-warm-contract` 15.611 / 15.696 ms） |
| 编译 `warm-lower` | 2.301 | — | 3.031 | 3.094 | +0.76 ms，来自热替换 B alpha 归一化体哈希与捕获键 |
| 编译 `warm-bytecode` | 0.654 | — | 0.764 | 0.788 | +0.12 ms，来自 `.ykb 5.0` 新增元数据字段 |
| 峰值工作集 `warm-peak` (MiB) | 27.86 | 29.3–30.6 | 29.26 | 29.58 | 处于检查点范围内 |
| 外部 Clang / LLD | 230.36 / 45.66 | — | 229.78 / 43.12 | 232.34 / 43.02 | 持平 |

  - 可重复性能差异分析：`warm-contract` 增长来自 `buildGenericDeclLogicalKeys` 为每个泛型声明在隔离 `DeclKeyTrialCtx` 中实例化占位视图并运行属性推断，是修复 V01 引入的确定性编译期开销（后续可通过按声明缓存并跳过无推断字段的 `std` 模板收敛，本轮不作投机性重构）。VM `alloc` 稳定较检查点增加约 `1.27 ms`，但本轮未改动 `ykrt/core/`，需在后续专门性能专项中排查。
- **未验证与遗留说明**：ARM64 真机未实跑；受宿主机可用虚拟内存（~1.75–1.9 GB）限制，`xmake build -r -j 4`、首轮 `yk_tests` 与单进程 `host_tests_asan` 曾触发 OOM/1455，已通过降低并发或分进程重跑完成全覆盖；`tests/fixtures/legacy_m6_b8/*.ykb` 被 `.gitignore` 忽略，提交时需 `git add -f`。停在当前工作树等待独立复审，未关闭 M6、未封存 `batch8`、未开启 M7 或 M6ex、未提交 Git。

### 第九轮整改：W01～W04 泛型契约与捕获来源重构、W05 复核、ABI 25 / `.ykb 6.0` 与终验

以 `c314445`（六审检查点，含 W05 局部修复）为基线，只处理 W01～W04 与 W05 指纹完整性复核、产物升版、回归与 N3 性能复核；不开启 M6ex（R10、S09、`.yklib` 格式 `2`），不改动 `docs/proj/m6/reviews.md`、`docs/adr/` 与 `docs/LANG.md`，保留既有冻结样本目录与历史探针，停在未提交工作树等待独立复审。

- **W01 / W04 泛型声明级、实例级与使用位置表示契约（任务 A1 / A3）**：
  - 根因：① `buildGenericDeclLogicalKeys` 在无擦除形参的全特化分支对整个字段递归应用 `maskInnerErased = true`，抹除了声明内固定写出的具体引用泛型实参（如 `Split<T>(val v: T, val xs: List<String>)` 在 `Split<Int>` 下丢失 `String`）；② 缓存键按擦除参数共享，并写入与首个具体实例比较后得到的 `ownIdentity` / `substParams` / `#inst-dep` 结果，导致 `Split<Item>` 与 `Split<String>` 调换实例化顺序后在新空间即产生虚假 `Split$String` 表示冲突。
  - 修复：`ykc/frontend/typechecker_modules.cpp` 重写 `buildGenericDeclLogicalKeys`：删除 `maskInnerErased = true` 与依赖首例的 `ownIdentity` / `substParams` 缓存回写；无擦除形参且无嵌套擦除时直接保留未掩码的完整类型；存在擦除或嵌套擦除形参时通过隔离 `DeclKeyTrialCtx`（`$decl_tp_<i>` 占位、`#param:<i>` / `#arg:<i>:<path>`）纯由声明本身判定 `#inst-dep:<name>` 与 `needsInstanceRepKey`（在 `commonBranchType`、`matchOverload`、`matchInterfaceMethodOverload`、`checkCallExpr` 与 `tryResolveGeneric*` 上接入 `noteTrialOverloadSensitivity`，且 `checkTypeParamConstraints` 对占位参数豁免拒绝），在无未标注体字段时跳过 `inferOneTypeUntypedProperties`；`computeTypeLayoutHashImpl` 与 `lowering.cpp` 的 `computeMigLayoutHashImpl` 增加 `includeLogicalKey` 与 `layoutPhysMemo` 防止递归回查污染；`TypeChecker` 将已用泛型实例登记到 `m_usedGenericInstTypes` 并填充 `HirModule::genericInstLogicalFields`，`lowering.cpp` 据此为 `canon` 与 `viewTid` 各实例输出独立 `rep-inst:`（沿用 `.ykb` / `.ykn` 既有 `inst_rep_*` 载体）。
- **W02 共享泛型函数/方法/闭包逻辑签名与捕获来源（任务 A2）**：
  - 根因：`migCallSigHash` / `migVSlotSigHash` 与 `formatCaptureIds` 消费已共享的物理类型（`AnyRef`），丢失共享泛型声明中的类型参数来源（`#tp:O<i>` / `#tp:F<i>`），致使 `val x = a` → `val x = b`、`c.v = y` → `c.v = x` 与返回类型 `A` → `B` 均被静默放行。
  - 修复：`HirCaptureIdentity` 增补 `logicalSemanticTypeKey` / `logicalStorageTypeKey`，`HirFunction` 增补 `logicalParamKeys` / `logicalReturnKey` / `logicalClosureTypeSigKey`，`hir_inliner.cpp` 同步克隆；在 `hir_pipeline.cpp` 的 `checkLogicalInput` 中、`prepareTemplates` 之后且在 `materializeTypeWitnesses` / `hir_layers` / `inlineHirModule` 之前调用 `populateSharedGenericLogicalContracts(mod)`（计时归入 `HirTimings::contractMs`），并以 `genericArgIsShared`（而非 `genericIdentityErased`，避免对已特化的 `Split$String.kind()` 误配占位符）匹配共享函数/方法/构造器/访问器/data 成员/`$VarBox`/`$Sam` 与闭包，保留插件 `$context` 槽同步（`hir_layers.cpp`）及 `m_declKeyTrial` 内 `AnyEquals`/`AnyHashCode`/`AnyToString` ↔ `Equals`/`HashCode`/`ToString`、`Call(_allocRefArray)` ↔ `RawArrayAlloc` 与 `matchesExpSig` 逆变占位参数等价规则；`lowering.cpp` 的 `buildHirFuncKeys`、`LocalFunc`、`ClosureCreate`、`migCallSigHash`、`migVSlotSigHash` 与 `formatCaptureIds` 统一消费这些逻辑键。
- **W03 捕获词法作用域、绑定方法引用来源与 W05 体指纹复核（任务 B）**：
  - 根因：`LocalBinding` / `CaptureOrigin` / `EnclosingThisCtx` 缺乏词法作用域路径，`shadowRank` 无法区分兄弟分支同名变量（`if`/`else`/`when`）；绑定方法引用（`a::get` → `b::get`）使用独立 `frefAlpha` 重新归一化，接收者总编为相同序号。
  - 修复：`FuncCheckState` 新增 `lexicalPathStack`、`lexicalCounters` 与 `ScopedLexicalTag`，覆盖局部函数、`while`/`do-while`/`for`/`defer`、普通块、`when` 分支与 `else`、Lambda、局部类型与 `if`/`else` 分支；`makeHirCaptureIdentity` 统一生成带 `scopePath` 的捕获身份，`collectExprCaptureOrigins` 追踪 Lambda 环境、局部类型捕获字段、`VarBox`、`LocalFunc` 捕获参数与 `ThisRef`，并覆盖全部 5 处 `fref` 创建点；`lowering.cpp` 的 `formatCaptureIds` 输出 `@scopePath` 与逻辑类型键，删除独立 `frefAlpha` 并以 `maskFreeRefs` + `boundLocals` + `formatCaptureIds` 生成 `capSuffix`/`frefCapH`。W05 复核保留既有枚举 `is`/`when`/`TypeWitnessConst` 修复，并在 `hashNormalizedExprImpl` 补齐 `CallbackAlloc`、`ObjGuard`、`LateinitCheck`、`GetSingleton`、`EnumFieldAccess`、`SafeCall`/`SafeMemberAccess`、`Return`、alpha `Break`/`Continue` `loopId`、`When`、`ArrayInitLambda`、`TypeWitnessDeriveNullable`、`LocalFuncCall`、`DataCopyCall`、`HirLValueStep`（含虚槽与函数标识）以及 `HirStmt::For`/`Assign`/`IncDec`。
- **基线失败证据（未改实现 `c314445`）**：
  - `build/rv6-work/baseline-rep.log`：`[batch7r] representation failures: 46`（W01 全模式失败重装均返回 `st=0` 且 `fresh` 读错）。
  - `build/rv6-work/baseline-hotswap-b.log`：`[hotswap-b] matrix failures: 135`（W02 `write`/`write2`/`generic`/`method`/`same` 均错误放行；W03 `sibling2`/`sibling`/`when`/`bound` 均错误放行；W04 `Item before String` 与跨模块均报错 `Split$String` 表示冲突）。
  - 历史六审独立探针 `build/independent6/` 记录：`value-final.exe all` 为 `logical vm/aot reload=0 read=0 isItem=0 isString=1`；`matrix-final.exe all` 中 `write`/`write2`/`method`/`generic`/`sibling2`/`bound`/`same` 均错误成功、`split` 新空间报 `Split$String` 冲突。
- **冻结旧产物与 ABI / 格式迁移（B8-11）**：
  - 改动生成端前由 `c314445` 真实编译冻结 `tests/fixtures/legacy_m6_rv6/`（`w01_v1/v2` 与 `w02_v1/v2` 的源码、`.ykb 5.0` 与 ABI 24 `.ykn` 共 12 文件及 `README.md`，记录 SHA-256 与重建命令；注意 `*.ykb` 被 `.gitignore` 忽略）。既有 `legacy_m6_v1/`、`legacy_m6_b7/`、`legacy_m6_b7r/`、`legacy_m6_b8/` 均未改动。
  - 将 `YK_RUNTIME_ABI_VERSION` 由 `24` 升至 `25`、`YK_BYTECODE_MAJOR_VERSION` 由 `5` 升至 `6`（Compiler ABI `1`、Dev ABI `1`、Plugin ABI `7` 与 `.yklib` 外层格式 `1` 保持不变），同步更新 `ykb_format.h`、`ykb_loader.c`、`vm_hotswap.c`（诊断更新为 `lacks 6.0 hot-replace migration metadata`）、`tests/c_header_check.c`、`tests/unit/test_m6.cpp` 与 `tests/host/batch7r_artifact_tests.cpp`（新增 `expectLegacyRv6Ykb` / `expectLegacyRv6Ykn`）。
- **验证结果（Windows x64 Release，同一最终源码）**：
  - 格式与差异：`xmake format-check`（150 文件）通过，`git diff --check` 无输出。
  - 构建：`xmake build -j 2` 通过（`build/rv6-work/build-x64-final.log`），构建期 `ykrt_core` 符号隔离通过；`llvm-nm` 独立复核 `ykrt_core.lib` 零 `ykrt_vm`/`ykc`/`ykdev` 未定义引用、`ykrt_vm.lib` 零 `ykc`/`ykdev` 未定义引用。
  - 头文件检查：严格 C11 `-std=c11 -Wall -Wextra -Werror -Wpedantic -pedantic-errors` 检查 `tests/c_header_check.c` 通过；x64 与 `aarch64` freestanding 检查 `tests/c_aot_image_header_check.c` 通过。
  - 全量常规与 GC 压力（`build/rv6-work/test-all-final.log`）：M5 插件矩阵、`yk_tests`（`unit 119/119`、`cases 62/62`，VM + AOT 文件/字节）、`pure_aot_test` 与 `host_tests`（全部 17 子组含 `batch7r` 七组与 `hotswap-b`、C11/C++20 双宿主、混跑、ACG）在常规与 `YK_GC_STRESS=1` 下全部退出码 `0`、0 失败。
  - ASan：`host_tests_asan` 通过 `xmake build -j 1 host_tests_asan` 构建。单进程执行 `host_tests_asan.exe`（`build/rv6-work/asan-run.log`）通过 `batch2`～`batch5` 与 `batch7` 五组（0 失败 0 报告）后在 `batch7r eligibility` 处触发 `AddressSanitizer: out of memory`（无内存错误报告）；随后分进程补跑 `batch7r` 全部七组（`eligibility`/`ctor`/`rep`/`view`/`sig`/`artifact`/`dev`）与 `hotswap-b` 全部退出码 `0`、0 失败、0 ASan 报告（插桩范围不含 `ykc.lib`，M3 宿主主测试无独立 `--only-m3` 参数未单独补跑）。
  - 六审独立探针重编复验（原目录未动，副本位于 `build/rv6-work/probes/`，常规与 `YK_GC_STRESS=1` 一致）：
    - `value-final`（`inf` 与 `all`/`split`）：VM 与 AOT 均 `reload=4 read=2 isItem=9 isString=9`。
    - `matrix-final all`：`method`/`generic`/`bound`/`sibling`/`sibling2`/`capture`/`write`/`write2`/`same`/`valuehot`/`local`/`typed`/`field`/`fref`/`globals`/`globalsok`/`inc`/`assign`/`enum`/`witness`/`when` 均按 VM=`4`、DEV=`3` 拒绝且理由同源；`split` 为 `fresh=0 value=12`、`vm=0 value=12`、`dev=1 value=12`；`unused`/`boundok`/`std` 保持允许；`collision` 维持 `fresh=0 value=2`、`vm=0 value=1`、`dev=1 value=1`（因 `v1.f` 与 `v2.g` 均捕获 `a` 且体为 `{ left() }`，按捕获身份 1 对 1 合法匹配并保留旧闭包返回值 `1`）。
  - ARM64 交叉构建：Release `xmake f -p windows -a arm64 -m release -y` + `xmake build -j 2`（含 `ykrt_core` 符号隔离与 freestanding 头检查）通过；`build/windows/arm64/release/bin/yani.exe`、`yani-host.exe` 与 x64 `yani.exe` 交叉生成的 `build/rv6-work/std_arm64.ykn` 均为 PE `0xAA64`。验证后已恢复 x64 Release 配置。**ARM64 真机未验证。**
- **N3 性能复核（`tests/bench.ps1`，Windows x64 Release，连续两轮各 3 进程中位数，ms；日志 `build/rv6-work/bench-r1.log` / `bench-r2.log`）**：

| 指标 | 初版基线 | 八轮参考 (`c314445`) | 本轮 Run 1 | 本轮 Run 2 | 说明 |
| --- | ---: | ---: | ---: | ---: | --- |
| VM `math` (100k) | 1.856 | 1.955 / 1.958 | 1.966 | 1.959 | 持平 |
| VM `call` (100k) | 4.998 | 4.946 / 4.933 | 5.042 | 5.027 | 持平 |
| VM `alloc` (100k) | 8.055 | 9.561 / 9.576 | 9.586 | 9.627 | 与八轮持平（未改 `ykrt/core/`，仍较早期 `8.294` 约 `+1.3 ms`） |
| GC `10000` (80% 活, 50% Wrapper) | 0.0875 | 0.0868 / 0.0942 | 0.0960 | 0.1054 | 存活/堆字节不变（`320000` / `426352`） |
| 编译 `warm-check` | 25.327 | 32.267 / 32.254 | 71.113 | 74.320 | 显著回退，主要来自 `warm-contract` |
| 编译 `warm-contract` | 0.446 | 8.211 / 8.095 | 44.811 | 45.823 | `+37 ms`，来自 `populateSharedGenericLogicalContracts` 对共享泛型执行隔离占位试检 |
| 编译 `scale128-warm-check` | 40.693 | 55.642 / 56.460 | 197.701 | 211.702 | `+148 ms`，由 `scale128-warm-contract` 主导 |
| 编译 `scale128-warm-contract` | — | 15.611 / 15.696 | 156.592 | 167.869 | 随 `std` 共享泛型函数/方法试检规模放大（`scale8`/`scale32`/`exports` 同样约 `149–162 ms`） |
| 编译 `warm-lower` | 2.301 | 3.031 / 3.094 | 3.450 | 3.612 | `+0.45 ms`，来自 `@scopePath`、`fref` 捕获身份与补齐的 W05 指纹遍历 |
| 编译 `warm-bytecode` | 0.654 | 0.764 / 0.788 | 0.901 | 0.965 | `+0.15 ms`，来自 `.ykb 6.0` 扩展迁移键字符串 |
| 峰值工作集 `warm-peak` (MiB) | 27.86 | 29.26 / 29.58 | 41.16 | 41.27 | `scale128-warm-peak` 约 `89.0–89.2 MiB`，主要来自隔离试检上下文 |
| 外部 Clang / LLD | 230.36 / 45.66 | 229.78 / 43.12 | 232.00 / 45.41 | 246.20 / 49.57 | 持平 |

  - 回退根因与后续方向：本轮 `populateSharedGenericLogicalContracts` 在每次编译 `checkLogicalInput` 阶段对模块内（含引入的 `std` 模板）所有共享泛型函数/方法执行隔离 `DeclKeyTrialCtx` 占位检查以获得逻辑参数来源，导致 `contract` 与峰值工作集大幅增长（属可重现的已知编译期开销，但本轮不以删除证明证据换取速度）。后续专项可通过跨编译缓存 `std` 声明契约、与 `buildGenericDeclLogicalKeys` 复用同一试检上下文及按需跳过未导出/未热替换声明收敛。
- **未验证与遗留说明**：ARM64 真机未实跑；单进程 `host_tests_asan` 因宿主机内存上限 OOM（分进程已覆盖 `batch7r` 全部七组与 `hotswap-b`，不含 `ykc.lib` 与无独立 CLI 开关的 M3 宿主主测试段）；N3 编译期 `contract` 与峰值内存存在明显回退待后续性能专项处理；`tests/fixtures/legacy_m6_rv6/*.ykb` 被 `.gitignore` 忽略，提交时需 `git add -f`。停在未提交工作树等待独立复审，未关闭 M6、未封存 `batch8`、未宣称 ABI 冻结、未启动 M6ex 或 M7。

### 第十轮整改：SymType 统一泛型契约、纯结构捕获身份、ABI 26 / `.ykb 7.0` 与性能恢复

以 `c314445` 之上的第九轮送审工作树（含七审文档与 `hotswap-b` `collision`/`move` 用例）为起点，聚焦七审确认的两个结构性问题（X01 / X03 泛型契约证据来源不统一与 X02 捕获/匿名声明依赖兄弟出现序号），不改 `docs/proj/m6/reviews.md`、`docs/adr/` 与 `docs/LANG.md`，保留全部既有冻结样本目录与 `build/seven-check/`、`build/seven-resume/` 证据，停在未提交工作树等待下一轮独立复审。

- **X01 / X03 统一泛型契约证据（任务 A）**：
  - 根因：X01 的直接根因是 `DeclKeyTrialCtx` 跟踪开关在 `registerTypeMembers` 首次推断后才开启，结构性根因是逻辑契约与正式类型检查脱节、依赖事后隔离试检猜来源；X03 的根因是 `buildGenericDeclLogicalKeys` 全特化分支跳过声明形参位置保留，且 `populateSharedGenericLogicalContracts` 只为共享实例补写逻辑签名。
  - 新设计：新增 `ykc/frontend/sym_type.hpp`（驻留 `SymTypeTable`、`SymTypeId`），在正式类型检查阶段直接记录形参来源（`#param:<i>` / `#tp:O<i>` / `#tp:F<i>`）、嵌套固定实参、`VarBox`、`Sam` 与实例依赖节点（`InstDependent` / `#inst-dep`）。`typechecker_modules.cpp` 彻底删除 `DeclKeyTrialCtx`、`populateSharedGenericLogicalContracts` 及占位/镜像/重叠辅助函数（净删千余行）；`hir_pipeline.cpp` 移除事后试检调用。
  - 正式重载敏感性判定直接使用声明上界重叠检查（`canSymArgOverlapParam`）与泛型候选数，命中依赖时直接标记 `InstDependent`；`buildGenericDeclLogicalKeys` 对全特化、共享与拆分实例统一从 `SymType` 产出声明级契约键，缺失证据保守置 `complete = false` 或 `#inst-dep`（`needsInstanceRepKey = true`）。同步修复 `instantiateGenericFunc` 临时 `DeclarationScope` 误清 `m_typeParamStack` 的崩溃与 `checkLambdaExpr` 的 `curLam.expectedReturnSymType` 弹窗后读取及显式参数 `SymType` 丢失。
  - 编译期环境收敛：一次编译保留正式检查、`planSharing`（共享资格证明）、`analyzeBoundGenericRuntimeDemands`（见证需求传播）与 `runSharedGenericVerifyProbes`（`ykdev` 重验），不再为恢复逻辑契约额外建立 `DeclKeyTrialCtx` 检查环境。
- **X02 无序号捕获与匿名声明身份（任务 B）**：
  - 根因：旧词法路径包含 `ifIdx`、`whenIdx`、`armIdx` 等兄弟出现序号，导致兄弟 `if` / `when` 臂重排被错误拆成两个单候选桶而误配旧回调，且无关前置插入会改变序号导致误拒。
  - 新设计：移除 `nextLexicalCounter` 与 `FuncCheckState::lexicalCounters`，`ScopedLexicalTag` 全部改为纯结构标签（`if.t`、`if.e`、`w`、`arm`、`else`、`blk`、`wh`、`dw`、`for`、`def`、`lam`、`lfn`、`ltype`）；`declareLocal` 在当前捕获屏障内记录同名同路径声明计数 `scopeDeclCount`（编码为 `#<scopeDeclCount>`）。`.ykb 7.0` 新增 `YK_YKB_TFLAG_AMBIG_CAPTURE`（类型迁移标志 `mig_flags`）与 `YK_YKB_FFLAG_AMBIG_CAPTURE`（函数迁移标志）。`vm_compat.c` 的 `match_bucket_indices` 即使在单候选桶内，只要旧或新条目带歧义标志，也强制要求非零匹配的 `outer` 与 `self` 体哈希，无法证明唯一即整批拒绝。
  - 修复过程中捕获并消除的真实缺陷：`checkPropertyAccessors`（getter / setter）、`checkTypePrimaryCtor` 与 `checkTypeSecondaryCtor` 四处 `isLocalOwner` 入口漏迁 `saved.lexicalPathStack` / `nextDeclScopeToken` / `allDeclCounts` / `createdLocalTypes`，致使匿名对象或局部类检查后外层作用域路径与声明计数被清空。
  - `collision` / `move`（`101 -> 1122`）原用例完整保留并通过，无关前置插入（`insert` `1 -> 11`）通过。
- **冻结旧产物与 ABI / 格式迁移（B8-11）**：
  - 修改生成端前由第九轮送审工作树真实编译冻结 `tests/fixtures/legacy_m6_rv7/`（`x01_v1/v2` 与 `x03_v1/v2` 的源码、`.ykb 6.0` 与 ABI 25 `.ykn` 共 12 文件及 `README.md`，含 SHA-256；注意 `*.ykb` 被 `.gitignore` 忽略）。既有 `legacy_m6_v1/`、`legacy_m6_b7/`、`legacy_m6_b7r/`、`legacy_m6_b8/`、`legacy_m6_rv6/` 均未改动。
  - 运行时 ABI `25 -> 26`、`.ykb` `6.0 -> 7.0`（拒绝 `6.x` 及更早）；Compiler ABI `1`、Dev ABI `1`、Plugin ABI `7` 与实验性 `.yklib` 外层格式 `1` 不变。同步更新 `runtime.h`、`ykb_format.h`、`ykb_loader.c`、`bytecode_emitter.cpp`、`vm_hotswap.c`、`tests/c_header_check.c`、`tests/unit/test_m6.cpp`（合成器补 `mig_flags` 字节与 `6.0`/`8.0`/`7.99` 拒绝断言）与 `tests/host/batch7r_artifact_tests.cpp`（新增 `expectLegacyRv7Ykb` / `expectLegacyRv7Ykn`）。
- **新增正式回归与探针复验**：
  - `tests/host/batch7r_rep_tests.cpp`：新增 `runX01OverloadInferredFieldMatrix()`（四重载 `isolated`、显式 `extract`、`twopick` 双序、七审双依赖 `both`、兼容改体、VM/AOT 文件与字节/跨模式 × 保活/GC 失败重装、双依赖重装精确校验 `rep-inst:zz.T<String>`、`ykdev` 同源原因与候选零初始化）与 `runX03SpecializedParamOriginMatrix()`（`get<Int,Int>`、`get<Item,Item>`、`T<Int,Int>.x` 显式/推断、`Outer<Int>.pick<Int>` O0→F0、固定 `Int` vs `A`、嵌套 `List<A>`→`List<B>`、闭包参数 `A`→`B`、保持来源改体与等价 `typealias Id<A>` 正例）。
  - `tests/host/hotswap_b_tests.cpp`：保留 `runW03CaptureAndBoundRefOriginMatrix` 既有 `collision`/`move`（`101 -> 1122`）及 W01～W05，新增 `runX02StructuralCaptureIdentityMatrix()`（兄弟 `if` 重排、参数条件 `when` 臂重排、前置无关 `if` 插入正例 `1 -> 11`、兄弟同名局部 `val` 歧义拒绝、捕获 `var`/`VarBox`、局部函数、匿名对象与绑定方法引用兄弟 `if` 重排拒绝与合法恢复）。
  - 七审探针副本（置于 `build/r10-work/`，原目录未动）：`r10_matrix`、`r10_pick`、`r10_value` 与 `r10_test` 全部符合预期（`isolated`/`otherpick`/`pick`/`twopick`/`typedpick`/`iffresh`/`ifpair`/`paramwhen`/`whenpair`/`same`/`sameref`/`valfield`/`splitret`/`ref` 均拒绝；`insert`/`move`/`collision`/`param`/`global`/`independent`/`unused`/`boundok`/`std`/`split` 均允许）。
- **终验结果（Windows x64 Release，同一最终源码）**：
  - 格式与差异：`xmake format-check`（151 文件）通过，`git diff --check` 无输出。
  - 构建：`xmake build -r -j 2` 通过（`build ok, spent 162.25s`），严格 C11 头检查与 x64 freestanding 头检查通过；`llvm-nm` 独立复核 `ykrt_core.lib` 零 `ykrt_vm`/`ykc`/`ykdev` 引用、`ykrt_vm.lib` 零 `ykc`/`ykdev` 引用。
  - 全量常规与 GC 压力：M5 插件矩阵、`yk_tests`（`unit 119/119`、`cases 62/62`，VM + AOT 文件/字节；需传 `build/windows/x64/release/ext_test_dll/yk_ext_test.dll`）、`pure_aot_test` 与 `host_tests`（全部 17 子组含 `batch7r` 七组与 `hotswap-b`）在常规与 `YK_GC_STRESS=1` 下全部退出码 `0`、0 失败。
  - ASan：`host_tests_asan` 构建通过；在 `ASAN_OPTIONS=quarantine_size_mb=16:thread_local_quarantine_size_kb=64` 下分进程跑通全部 14 组（`--only-main`、`--only-batch2`～`batch7`、`--only-batch7r` 七组、`--only-hotswap-b`），全部 `exit=0`、零 ASan 报告（插桩范围不含 `ykc.lib`）。
  - ARM64 交叉构建：Release `xmake f -p windows -a arm64 -m release -y` + `xmake build -j 2` 通过（`arm64 build exit=0`，`yani.exe`/`yani-host.exe` 为 `0xAA64`），x64 `yani.exe` 交叉生成的 `build/r10-work/std_arm64_out/std.ykn` 为 `0xAA64`；已恢复 x64 Release 配置。**ARM64 真机未验证。**
- **性能复核（`tests/bench.ps1`，Windows x64 Release，连续两轮各 3 进程中位数，ms；日志 `build/r10-work/bench-r1.log` / `bench-r2.log`）**：

| 指标 | 八轮参考 (`c314445`) | 九轮送审版 | 本轮 Run 1 | 本轮 Run 2 | 说明 |
| --- | ---: | ---: | ---: | ---: | --- |
| VM `math` (100k) | 1.955 / 1.958 | 1.966 / 1.959 | 1.951 | 1.951 | 持平 |
| VM `call` (100k) | 4.946 / 4.933 | 5.042 / 5.027 | 4.964 | 4.993 | 持平 |
| VM `alloc` (100k) | 9.561 / 9.576 | 9.586 / 9.627 | 9.606 | 9.637 | 持平 |
| GC `10000` (80% 活, 50% Wrapper) | 0.0868 / 0.0942 | 0.0960 / 0.1054 | 0.0881 | 0.0909 | 持平，存活/堆不变（`320000` / `426352`） |
| 编译 `warm-check` | 32.267 / 32.254 | 71.113 / 74.320 | 32.142 | 32.320 | 恢复至八轮基线（较九轮 −55%） |
| 编译 `warm-contract` | 8.211 / 8.095 | 44.811 / 45.823 | 0.657 | 0.684 | 较九轮快约 66×，较八轮快约 12× |
| 编译 `scale128-warm-check` | 55.642 / 56.460 | 197.701 / 211.702 | 49.444 | 50.578 | 较九轮 −76%，优于八轮基线 |
| 编译 `scale128-warm-contract` | 15.611 / 15.696 | 156.592 / 167.869 | 0.509 | 0.517 | 较九轮快约 310×，较八轮快约 30× |
| 编译 `exports-warm-contract` | — | ~149–162 | 0.750 | 0.770 | 大幅收敛 |
| 编译 `warm-lower` | 3.031 / 3.094 | 3.450 / 3.612 | 3.158 | 3.227 | 略降 |
| 编译 `warm-bytecode` | 0.764 / 0.788 | 0.901 / 0.965 | 0.752 | 0.759 | 恢复至八轮基线 |
| 峰值工作集 `warm-peak` (MiB) | 29.26 / 29.58 | 41.16 / 41.27 | 29.29 | 29.23 | 恢复至八轮基线 |
| 峰值工作集 `scale128-warm-peak` (MiB) | — | 89.0–89.2 | 29.69 | 29.67 | 较九轮下降约 59 MiB（−67%） |
| 外部 Clang / LLD | 229.78 / 43.12 | 232.00 / 45.41 | 230.28 / 44.22 | 238.00 / 43.03 | 持平 |

- **未验证与遗留说明**：ARM64 真机未实跑；`host_tests_asan` 不插桩 `ykc.lib`，且未在单进程内一次性跑完全部 14 组（已分进程 14/14 全绿）；`tests/fixtures/legacy_m6_rv6/*.ykb` 与 `legacy_m6_rv7/*.ykb` 被 `.gitignore` 忽略，提交时需 `git add -f`。停在未提交工作树等待下一轮独立架构复审，未关闭 M6、未封存 `batch8`、未宣称 ABI 冻结、未启动 M6ex 或 M7。

### 第十一轮整改：逻辑泛型推断传播、分支合并、Unknown 与 InstDependent 拆分及 ABI 27 / `.ykb 8.0`

以 `c314445` 之上的第十轮送审工作树为起点，根据第八轮独立复审报告的 **Y01（P0）** 与 **Y02（P1）** 完善 `SymType` 传播与消费规则；不恢复 `DeclKeyTrialCtx` / `ensureDeclKeyTrial` / `populateSharedGenericLogicalContracts` 等已删机制，不修改 `docs/proj/m6/reviews.md`、`docs/adr/` 与 `docs/LANG.md`，保留全部既有冻结样本目录与历史复审目录（本轮探针与日志置于 `build/r11-work/`），停在未提交工作树等待下一轮独立复审。

- **Y01 / Y02 共同根因**：
  1. 泛型推断仅保存具体 `TypeId` 而丢弃调用方逻辑 `SymType` 绑定，且 `tryResolveGenericFuncCall` / `ExtCall` / `MethodCall` / `TypeCtorCall` / `EnumVariantCall` 未统一推导与传递返回/构造 `SymType`，导致 `ident(a)` / `Boxed(a)` 等推断调用退化为 `#inst-dep` 或 `#unknown`。
  2. `checkWhenExpr`、`checkBlock`、`checkIfExpr`（`Nothing`/`expectedType`）、`checkSafeMemberAccessExpr`、`checkIndexAccessExpr`、`checkNullAssertExpr`、`checkPropagateExpr`、`checkTypeCastExpr`、`Elvis`、`coerceExprToType`、`wrapWithSmartCastIfNeeded`、`wrapUncheckedRefCastIfNeeded` 与 `buildCompactArrayFromElems`（覆盖 `vararg` / `listOf` / `arrayListOf` / `arrayOf`）存在 `SymType` 漏传或未合并路径。
  3. 成员/方法读取（`checkMemberAccessOnExpr`、`checkIdentExpr`、`checkCallOnMemberExpr`）直接透传声明 `pm.symType` 而未按接收者替换 `O:i`（否则会把 `Boxed<T>.value` 的 `O:0` 误认作外层 `T<A, B>` 的 `A`）。
  4. `SymTypeKind::InstDependent` 混用了合法实例依赖与证据缺失两种语义，且 `vm_compat.c` 将 `#inst-dep == #inst-dep`、`#unknown == #unknown`、`#invalid == #invalid` 与空键当成相等证据。
- **核心设计整改**：
  - **`SymType` 语义拆分与递归安全**（`ykc/frontend/sym_type.hpp`）：新增 `SymTypeKind::Unknown`（`#unknown`），提供 `unknown()`、`isUnknown()`、`containsUnknown()` 与 `containsUnproven()`；阻止 `internNullable` 塌缩 `InstDependent` 或 `Unknown`；`substitute` 在缺少 `funcArgs` 或非空 `ownerArgs` 越界时返回 `m_unknown` 并递归传播；`format` 区分 `#unknown`、`#inst-dep` 与非所有者 `#fparam:<i>`。复核值拷贝驻留路径，避免新增节点使旧容器引用失效。
  - **正式推断同步推导逻辑实参**（`typechecker.hpp`、`typechecker_modules.cpp`、`typechecker_generics.cpp`）：新增 `unifySymTypeName`（支持 `Sam`、可空匹配、带环保护的 `typealias` 展开、`Function`、各类数组/`Range`、经 `superIfaceSymTypes` 协变上溯如 `ArrayList<A> -> List<Z>`、环保护与 `commonBranchSymType` 合并）、`tryInferGenericSymArgs`、`extractOwnerSymArgs`、`substituteOwnerSymType` 与 `resolveCallReturnSymType`；接通泛型函数、扩展方法（可变/非可变）、方法、构造、枚举变体及 `ensureBoxedClass`（`O:0`），并处理同目多候选与 `vararg` 解包。
  - **分支与表达式一致传播**（`typechecker_modules.cpp`、`typechecker.cpp`、`typechecker_expr.cpp`）：重写 `commonBranchSymType` 统一处理 `Unknown`、`InstDependent`、同源可空（`A` 与 `A?` 得 `A?`）与具体共同类型；`deriveFallbackSymType` 等兜底路径改返 `unknown()`；`makeHirCaptureIdentity` 对缺失键写 `#unknown`；`FuncCheckState` 新增 `activePropSymType`；补齐 `when`、`if`、`block`、`SafeMemberAccess`、`IndexAccess`、`NullAssert`、`Propagate`、`TypeCast`、`Elvis`、`ClosureCall`、`DataCopyCall`、`LateinitCheck`、`coerceExprToType`、`buildCompactArrayFromElems`（全部 4 条返回路径）及成员访问 `substituteOwnerSymType`。`inferOneTypeUntypedProperties` 仅在 `containsInstDependent && !containsUnknown` 时同步共享视图字段。
  - **未证契约传播与保守拒绝**（`hir.hpp`、`lir.hpp`、`lowering.cpp`、`bytecode_emitter.cpp`、`type_rep.c`、`vm_compat.c`）：`GenericDeclLogicalKeys` 新增 `hasUnprovenEvidence`，递归涵盖 `superIfaceSymTypes`、`slotParamSymTypes` 与 `slotRetSymTypes`；`lowering.cpp` 增加 `hasUnprovenKey` / `hasUnprovenCapture` / `clampNormalHash`，对未证类型、全局、函数及捕获写 `YK_YKB_*FLAG_UNPROVEN_CONTRACT` 与 `YK_TYPE_REP_UNPROVEN`（`0xFFFFFFFFFFFFFFFFULL`）；`type_rep.c` 拒绝未证表示契约；`vm_compat.c` 新增 `key_is_unproven` / `type_is_unproven` / `func_is_unproven`，在类型、函数（含 1a 空键与空 `closure_type_sig`）与全局判定中一律拒绝未证契约。
- **冻结旧产物与版本迁移（B8-11）**：
  - 因旧 `.ykb 7.0` / ABI 26 已将 `#inst-dep` 哈希进 `mig_layout_hash` / `rep_hash` / 签名哈希，运行期无法从旧哈希辨别证据是否缺失，故在修改生成端前由第十轮送审版真实编译冻结 `tests/fixtures/legacy_m6_rv8/`（`y01_v1/v2`、`y02_v1/v2` 源码、`.ykb 7.0` 与 ABI 26 `.ykn` 共 12 文件及 `README.md`，含 SHA-256；`*.ykb` 被 `.gitignore` 忽略）。
  - 升级 `YK_RUNTIME_ABI_VERSION` `26 -> 27`、`YK_BYTECODE_MAJOR_VERSION` `7 -> 8`（`.ykb 8.0`），新增 `YK_YKB_GFLAG_UNPROVEN_CONTRACT (1u << 4)`、`YK_YKB_TFLAG_UNPROVEN_CONTRACT (1u << 1)`、`YK_YKB_FFLAG_UNPROVEN_CONTRACT (1u << 3)` 并更新 `ykb_loader.c` 掩码（`0xFC` / `0xE0` / `0xF0`）。Compiler ABI `1`、Dev ABI `1`、Plugin ABI `7` 与 `.yklib` 外层格式 `1` 不变。
- **实际 `.ykb` 捕获键对照**（`build/eight-review/capture-keys.txt` vs `build/r11-work/capture-keys.txt`）：
  - `capid1.ykb` / `flag1.ykb`：`#inst-dep:#inst-dep` → `#tp:F0:#tp:F0`（与 `capexplicit1.ykb` 一致）。
  - `capid2.ykb` / `flag2.ykb`：`#inst-dep:#inst-dep` → `#tp:F1:#tp:F1`（与 `capexplicit2.ykb` 一致）。
- **独立探针与新增正式回归**：
  - 重编链接第八轮探针至 `build/r11-work/`（原 `build/eight-review/` 未改），常规（`test0.log`）与 `YK_GC_STRESS=1`（`test1.log`）结果一致：`capid` 与 `flag` 从 `vm=0 value=99 / dev=1 value=99` 变为 `vm=4 value=2 / dev=3 value=2`；`idint`、`explicitint`、`whenint`、`branchint`、`boxint` 从 `vm=0 value=1 / dev=1 value=1` 变为 `vm=4 value=1 / dev=3 value=1`（`incompatible class field layout change on 'T<Int, Int>'`）；`idref`/`explicitref`/`whenref`/`branchref` 均在逻辑字段 `T<*, *>` 处拒绝（不再仅靠 `rep-inst:`）；`old`/`pos`/`insert`/`boundok`/`split`/`collision`/`unused`/`std` 正例均通过；`pick`/`value` 双模逻辑重载均返回 `4`；`matrix` 21 项负例均被 VM 与 dev 同源拒绝；`extra_x01.log` 中 `isolated` 拒于 `T<*>`、`both` 拒于 `rep-inst:zz.T<String>`、`insert` 放行。
  - 新增正式测试：`tests/host/hotswap_b_tests.cpp` 的 `runY01InferredCaptureOriginMatrix()`（14 场景含 `var`/VarBox、两层泛型、子接口协变实参、等价转换与固定来源改体正例及 `ykdev` 恢复）、`tests/host/batch7r_rep_tests.cpp` 的 `runY02InferredFieldOriginMatrix()`（8 场景含 `T<Int, Int>`/`T<Item, Item>`、嵌套 `List<A>`、可空 `A?`、函数 `(A)->A`、VM 与 AOT 文件/字节同空间失败重装）、`tests/host/batch7r_artifact_tests.cpp` 的 `expectLegacyRv8Ykb` / `expectLegacyRv8Ykn`、`tests/unit/test_m6.cpp` 的 `m6_r11_symtype_unknown_and_capture_keys`（测 `SymTypeTable`、实产 `.ykb 8.0` 捕获键及 `ykvm_compat_build_plan` 拒绝 `#inst-dep` / `#unknown` / `#invalid` / `std.List<#unknown>` / `""`）。
- **终验结果（Windows x64 Release）**：
  - 全量 `xmake test-all`（常规与 `YK_GC_STRESS=1`）：M5 插件矩阵、`yk_tests`（`unit 120/120`、`cases 62/62`，VM + AOT 文件/字节）、`pure_aot_test`、`host_tests`（全部 14 组含 `batch7r` 七组与 `hotswap-b`）全部退出码 `0`、0 失败。
  - ASan：完整单进程 `host_tests_asan`（`ASAN_OPTIONS=quarantine_size_mb=16:thread_local_quarantine_size_kb=64`）全部 14 组退出码 `0`、0 失败、零 ASan 报告（插桩不含 `ykc.lib`）。
  - 头文件与符号隔离：`clang -std=c11 -Wall -Wextra -Wpedantic -Werror`（`c_header_check.c`、`c_aot_header_check.c`）、C++20 SDK 检查、x64/ARM64 freestanding 头检查均通过；`llvm-nm -u` 确认 `ykrt_core` 零 `ykvm`/`ykc`/`ykdev`、`ykrt_vm` 零 `ykc`/`ykdev`、`ykc` 零 `ykvm` 引用。
  - 格式与 ARM64 交叉构建：对 5 个修改文件执行 `clang-format -i`（仅空白/换行调整，发生在 `test-all` 与基准之后）后，`xmake format-check`（151 文件）与 `git diff --check` 均通过；ARM64 Release 交叉构建（`xmake f -p windows -a arm64 -m release -y` + `xmake build -j 2 yani yani_host yk_std_modules`）通过（`yani.exe`、`yani-host.exe` 均为 `0xAA64`），x64 `yani.exe` 交叉生成 `build/r11-work/std_arm64_out/std.ykn` 为 `0xAA64`（`1284096` 字节），验证后已恢复 x64 Release 配置（`restore_x64=0`）。**ARM64 真机未验证。**
- **性能复核（`tests/bench.ps1`，Windows x64 Release，连续两轮各 3 进程中位数，ms；日志 `build/r11-work/bench1.txt` / `bench2.txt`）**：

| 指标 | 十轮送审版 (Run 1 / Run 2) | 本轮 Run 1 | 本轮 Run 2 | 说明 |
| --- | ---: | ---: | ---: | --- |
| VM `math` (100k) | 1.951 / 1.951 | 1.943 | 1.953 | 持平 |
| VM `call` (100k) | 4.964 / 4.993 | 4.977 | 5.136 | 基本持平 |
| VM `alloc` (100k) | 9.606 / 9.637 | 9.832 | 9.722 | 基本持平（+1%～2%） |
| GC `10000` (80% 活, 50% Wrapper) | 0.0881 / 0.0909 | 0.0854 | 0.0995 | 持平，存活/堆不变（`320000` / `426352`） |
| 编译 `warm-check` | 32.142 / 32.320 | 33.314 | 33.558 | +3.6%～3.8% |
| 编译 `warm-contract` | 0.657 / 0.684 | 0.667 | 0.666 | 持平 |
| 编译 `warm-lower` | 3.158 / 3.227 | 3.243 | 3.281 | +1.7%～2.7% |
| 编译 `warm-bytecode` | 0.752 / 0.759 | 0.768 | 0.770 | +1.5%～2.1% |
| 编译 `scale8-warm-check` / `contract` | — | 25.313 / 0.367 | 26.392 / 0.370 | 稳定 |
| 编译 `scale32-warm-check` / `contract` | — | 29.044 / 0.396 | 29.292 / 0.400 | 稳定 |
| 编译 `scale128-warm-check` | 49.444 / 50.578 | 50.495 | 51.970 | +2.1%～2.8% |
| 编译 `scale128-warm-contract` | 0.509 / 0.517 | 0.506 | 0.526 | 持平 |
| 编译 `exports-warm-check` / `contract` | — / 0.750–0.770 | 33.068 / 0.781 | 33.359 / 0.781 | 持平（`shared=32`, `spec=0`） |
| 峰值工作集 `warm-peak` (MiB) | 29.29 / 29.23 | 29.34 | 29.39 | 持平 |
| 峰值工作集 `scale128-warm-peak` (MiB) | 29.69 / 29.67 | 30.37 | 29.80 | 持平 |
| 外部 Clang / LLD | 230.28–238.00 / 43.03–44.22 | 237.46 / 42.56 | 232.17 / 48.05 | 持平 |

- **未验证与遗留说明**：ARM64 真机未实跑；`host_tests_asan` 不插桩 `ykc.lib`；`tests/fixtures/legacy_m6_rv6/*.ykb`、`legacy_m6_rv7/*.ykb` 与 `legacy_m6_rv8/*.ykb` 被 `.gitignore` 忽略，提交时需 `git add -f`；`clang-format -i`（仅空白/换行调整）在 `xmake test-all` 与 `tests/bench.ps1` 之后执行。停在未提交工作树等待下一轮独立复审，未关闭 M6、未封存 `batch8`、未宣称 ABI 冻结、未启动 M6ex 或 M7。

### 第十二轮整改：形参按所属声明替换、绑定来源补齐及 ABI 28 / `.ykb 9.0`

以 `f0abbed` 为起点，处理第九轮独立复审报告的 **Z01（P0）**。只保留 `SymTypeTable` 路线，不恢复占位试检，不改 `docs/LANG.md`、`docs/adr/` 与 `docs/proj/m6/reviews.md`，既有冻结样本目录未动。本轮在 Linux aarch64 上施工，**未运行 Windows 运行时**，下文分别列出已验证与待验收的内容。

- **根因**：
  1. `h` 经 `when (val h = …)`、`for`、解构绑定时没有登记逻辑类型。`h.get(1)` 需要把返回类型 `V`（`Hold` 的第 0 个所有者形参）换成接收者的实参，此时却拿不到接收者的实参。
  2. `SymTypeTable::substitute(id, ownerArgs, funcArgs)` 把空 `ownerArgs` 同时当作“声明没有所有者形参”“允许保留”和“应当替换但缺实参”。第三种情况因此原样返回被调声明的 `#tp:O0`。
  3. 形参节点只记录“所有者 / 函数 + 序号”，不记录属于哪个声明。逃逸的 `O0` 进入调用方后与调用方自己的 `O0` 无法区分，在没有所有者形参的 `make` 里也不会被发现。
  4. 第十一轮的 `Unknown` 判据只拒绝显式缺失的证据。`#tp:O0` 形式合法，两版又相同，VM 与 `ykdev` 都视为已证明相等。
- **替换规则**（`ykc/frontend/sym_type.hpp`）：形参身份改为“声明 + 所有者 / 函数 + 序号”，替换环境 `SymTypeSubst` 显式登记必须替换的声明。

| 情形 | 结果 |
| --- | --- |
| 声明类型不含形参 | 原样返回 |
| 形参所属声明未登记 | 属于仍有效的外层环境，保留原身份（部分替换） |
| 已登记，该位置有实参 | 换成实参，嵌套位置逐层处理 |
| 已登记，缺少该位置的实参 | `Unknown` |
| 结果跨回调用方 | `confineSymType` 复核，出现当前声明环境以外的形参即为 `Unknown` |

  `format` 按契约所属声明输出 `#tp:O<i>` / `#tp:F<i>`，环境外的形参输出 `#unknown`。嵌套声明的外层同类形参追加层级后缀，避免与内层同编号形参写成同一个键。全部 `substitute` 调用点都已改为登记式：成员与返回值、构造与枚举变体、父接口上溯和接口槽合并。
- **来源传播**（`typechecker*.cpp`）：
  - 节点未登记逻辑类型时，`symTypeOf` 按其引用的真实声明推导，不再用具体类型补写来源。共享实例会把形参绑定到 `AnyRef` 或上界，具体类型相等不能说明来源；`independentConcreteSym` 只在具体类型与当前全部形参绑定无关时才采信。
  - 补齐 `when` 主体、`for` 变量（按实际选定的迭代协议）、解构与 `for` 解构（按真实 `componentN()`）、Lambda 参数与接收者、Lambda 参数解构、SAM、局部函数参数、显式与隐式接收者、智能转换、属性与类委托、成员与扩展属性、函数引用、`return@label` 等入口。没有按测试类型名特判。
  - 被检查的声明进入自己的形参环境（`SymEnvironment`），不受首个触发者的同名形参影响。
- **来源的收窄、去空与改写**：送审前两轮独立对抗复核构造出一批仍被放行的反例，逐类修正如下。
  - **类型检查**：`is` 收窄后来源取自检查目标，不再沿用原值。收窄是否生效随实例变化时（如 `a: A` 经 `a is Item`）记为 `Unknown`；对所有实例都成立时（`AnyRef` 收窄、`Node<A>` 收窄为 `Leaf<A>`、有接口上界的形参）保留证据。对非空值检查 `is T?` 时语言不改变类型，来源也不变。`&&`、多分支、赋值与 `if` / `when` 汇合同此规则。登记来源不改变本实例的类型，也就不影响重载选择与诊断。
  - **去空**：形参可绑定可空类型时，`a` 与 `a!!` 不是同一类型。逻辑类型新增去空节点，键写作 `#tp:F<i>!`；上界排除可空实参的形参不加标记。基线把两者写成同一个键，旧闭包里的 `null` 可以进入按非空编译的新体。`a != null` 又是另一种情形：语言不因 `==` 比较收窄 `AnyRef?`、接口与函数类型，形参绑定为它们时 `a` 仍是原类型，因此键写作 `#tp:F<i>~`（来自 `A?` 时为 `#tp:F<i>?~`），不与 `!!` 的结果等同。`!== null` 总会收窄，按去空处理。
  - **别名**：别名目标在声明环境中解析，不再被使用处的同名形参捕获，也不会把错误结果写进按声明缓存的表。
  - **inline**：展开后闭包属于调用方。调用点登记被调形参在调用方环境中的键（`HirInlineOrigin`），展开时改写闭包的捕获键与签名键，缺少来源的写作 `#unknown`；嵌套 inline 逐层改写，调用方传入的 Lambda 不重复改写。
  - **调用实参**：已有实参而来源未证时，类型实参记为 `Unknown`，不再改用推断出的具体类型。函数体内出现过随实例变化的收窄后，其余位置的具体类型回退也不再采信。推断阶段试检 Lambda 时一并求出其来源，供正式检查实参使用，`run { arrayListOf(a).apply { … } }` 这类嵌套写法因此保留证据。
  - **具体类型回退**：形参绑定含被擦除的引用部分时（`Sp<Item>`、`Item?`），由其成员派生的具体类型不能充当来源；没有擦除部分的值类型实例单独特化，仍可采信。
- **连带修复**：以下问题与 Z01 同源，基线均可复现。
  - 推断字段会取错**真实类型**：`class Two<T, U>(t: T, u: U) { val f = when (val h = Hold(u)) { else -> h.get(1) } }`，基线把 `Two<String, Item>.f` 当成 `String`。
  - 继承的接口默认方法按实现类的同名形参解析：`Pair2<T, K> : Sink<K>` 的 `put(t: T)` 在基线接受 `T` 的实参而非 `K` 的。
  - `class D<K>(…)` 的多个类委托、成员扩展属性与委托字段会登记错误或缺失的来源；成员扩展属性的访问器体内按名书写所属形参，基线报 `unknown type`。
- **实际捕获键**（真实 `.ykb`，`make<A, B>` 内 `x` 的“语义类型:存储类型”）：

| 绑定 | 基线，来源 `a` → `b` | 本轮，来源 `a` → `b` |
| --- | --- | --- |
| `val h = Hold(…)` | `#tp:F0` → `#tp:F1` | `#tp:F0` → `#tp:F1` |
| `when` / `for` / 解构 | `#tp:O0` → `#tp:O0`（放行） | `#tp:F0` → `#tp:F1`（拒绝） |
| 同上，`h.all(1): List<V>` | `std.List<#tp:O0>` → 相同（放行） | `std.List<#tp:F0>` → `std.List<#tp:F1>`（拒绝） |
| `class Own<P, Q>` 内 `Hold(q)` → `Hold(p)` | `#tp:O0` → `#tp:O0`（放行） | `#tp:O1` → `#tp:O0`（拒绝） |

- **升版依据（B8-11）**：运行期不能识别旧键的错误来源。`z01_owner` 的旧产物里，实际来自 `Q` 的 `x` 写成 `#tp:O0`，与新编译器为 `P` 写出的正确键逐字相同，也没有未证标志；真实旧编译器的 v1 配新编译器的 v2，共用判据给出放行。字段键同源，已哈希进 `mig_layout_hash` 与 AOT 共用的 `rep_hash`。故 `YK_RUNTIME_ABI_VERSION` `27 -> 28`，`.ykb` 主版本 `8 -> 9`；编译器 / 开发服务 / 插件 ABI 与 `.yklib` 格式不变。改动生成端前由 `f0abbed` 的真实编译器冻结 [`legacy_m6_rv9/`](../../../tests/fixtures/ykb8_abi27_origins/README.md)（6 份源码与 6 份 `.ykb 8.0`）。**ABI 27 `.ykn` 样本须在 Windows 以 `f0abbed` 生成，尚未冻结。**
- **正式回归**：
  - `tests/host/hotswap_b_tests.cpp` 的 `runZ01ReceiverOriginMatrix()`：16 种绑定形态各一负例一正例，另有 inline 闭包、去空、容器元素类型随实例变化、仅方法形参、推断与显式等价、部分替换与未证接收者。负例经直接 VM 与 `ykdev` 双路检查拒绝理由、候选未初始化、旧闭包与代数不变，以及随后的合法修改可恢复。
  - `tests/host/batch7r_rep_tests.cpp`：字段来源经 `when` 接收者、属性委托、继承接口属性与接口方法的正负例。
  - `tests/host/batch7r_artifact_tests.cpp`：6 份真实 `.ykb 8.0` 的冷装载与热替换拒绝。
  - `tests/unit/test_m6.cpp`：`m6_r12_declaration_scoped_substitution` 覆盖上表全部替换、去空与 null 比较情形；`m6_r12_receiver_origin_in_artifacts` 对 24 种绑定形态核对真实 `.ykb` 的捕获键与共用判据，另有 15 项单侧键（含应当未证的情形），并含两项真实类型错误与一项“登记来源不改变类型”的编译回归。
- **Linux 实际验证**（aarch64，Clang 20.1.8；真实 `ykc` 全部源码，真实 `vm_compat.c`、`ykb_loader.c`、`yklib_loader.c`）：
  - `ykc` 以 `-Wall -Wextra` 编译零警告。临时构建只做了 [`legacy_m6_rv9`](../../../tests/fixtures/ykb8_abi27_origins/README.md) 说明中的两处等价处理，未进入仓库。
  - `test_m6.cpp` 的 3 个平台无关用例（`m6_r11_symtype_unknown_and_capture_keys` 与两个 `m6_r12_*`）0 失败。只含 Z01 绑定形态的同一份产物级用例在基线上失败，得到的正是 `#tp:O0:#tp:O0`。
  - 432 组源码对检查真实字节码的静态判据。修复基线误放行 53 组，恢复基线误拒的合法更新 58 组。仍误放行 1 组，即下文须裁决的实例集问题。另有 1 组预期为拒绝而实际放行，核对后是用例预期写错（两版捕获的变量声明类型都是 `AnyRef`）。比基线多拒绝 1 组（同一引用按两个形参检查），另有 9 组合法修改与基线一样被其他规则拒绝。20 组新旧编译器都无法编译，没有结论。
  - 差分模糊测试：把泛型函数的捕获键代入实参，与手工特化的同一函数对照，最终源码上共 11400 个捕获，其中 765 个未证，其余 10635 个均与特化版本一致。此前一轮曾有 1 处不一致：共享视图上的成员经 `!== null` 检查后不作智能转换（见下文基线问题），手工特化版会，判定为对照方法的误报。随机片段的新旧诊断对照 5547 次，无差异。
  - 从仓库测试与样例抽取的 1224 份源码新旧对照（360 份可编译）：诊断差异 0，AOT C 文本差异 0，新增未证契约 0；6 份契约键变化，均为来源修正。
  - ASan + UBSan 构建运行上述单元测试与 432 组源码对。除下文 `lowerLocalFuncCallExpr` 的基线缺陷（3 组）外无报告。
  - 宿主矩阵用替身检查静态判据：Z01 用例全部符合预期，其余失败集合与基线相同，均因替身不执行代码。**替身不执行字节码，不能当作正式运行时通过的证据。**
  - 新装载器读取 6 份真实 `.ykb 8.0` 样本，均在头部拒绝。
- **性能（Linux，仅新旧相对比较，不能与 Windows 数据横向比较）**：以 `tests/bench.cpp` 的编译部分构建，绑定单核交替运行各 14 次取最小值。整条编译流水线的指令数 +2.8%；类型检查阶段 +4%～7%（约 1.5 ms），`lower` 持平，峰值工作集约 +0.6 MiB。没有重复整模块检查，没有新增检查器实例。
- **能力边界**：以下合法源码可以编译、冷装载和运行，更新时可能因证据不足被整批拒绝，不会误放行。
  - 有多个同元数泛型重载、且实参依赖形参的调用，返回来源按 `#inst-dep` 处理。
  - 形参类型的值经 `is` 收窄为具体类型，非空值按可能可空的形参检查（`r: AnyRef`、`r is A`，`A` 无上界），或同一引用先后按两个形参检查，随后被闭包捕获。
  - 同一捕获在两版之间由 `a != null` 改为 `a!!`，或反过来：两者在 `AnyRef?` 实例中类型不同，按来源变化拒绝。
  - 结果类型只能从 `Item?`、`Sp<Item>` 这类实参的成员得知，没有声明级证据。
  - 函数契约键的所有者前缀取首个触发实例的显示名。新版改变实例化顺序时，同一函数可能被判为已删除。基线已有此行为。
- **未解决、须由主人裁决的热替换问题（基线已有，与形参来源无关）**：新函数体只按新版出现的实例检查。v1 有 `make<String, Item>`，v2 改为只有 `make<Item, Item>` 且函数体新增 `c.v = a`（`a: A`、`c: Cell<B>`），两者共用 `make$AnyRef_AnyRef`，键完全一致，更新被放行。存量的 `make<String, Item>` 闭包随后会把 `String` 写进 `Cell<Item>`。产物不记录旧版有过哪些逻辑实例，单看键无法判断。备选方案：
  1. 编译期拒绝：泛型体内依赖具体实例才成立的赋值与实参（如 `A` 赋给 `B`）在共享函数中标记未证。改动最小，不改产物格式，但此类函数每次更新都会被拒绝。
  2. 产物记录共享函数的逻辑实例集，更新时用旧实例重验新函数体。最精确，需要增加产物内容，且 VM 单独热替换时没有类型检查器可用。
  3. 产物记录实例集，仅当含闭包的共享函数减少实例时拒绝。实现较简单，会误拒删除调用点这类常见修改。

  建议采用方案 1。它涉及“修改普通函数实现”的更新范围，本轮未擅自改动。
- **审查中发现、与 Z01 无关而未改的基线问题**：
  - `typechecker_expr.cpp` 的 `coerceExprToType(std::move(he.body), …, he.body->loc, …)` 依赖实参求值顺序，MSVC 下可用，Clang 下会解引用空指针。
  - `lowering.cpp` 的 `lowerLocalFuncCallExpr` 在容器扩容后继续使用旧引用，局部函数内的泛型 Lambda 可能触发崩溃。
  - 委托到泛型接口的类（`class D(s: A<Item>) : A<Item> by s`）无法编译。
  - 接口默认方法块体内按名书写接口形参（`val x: E = …`）报 `unknown type`；经类类型接收者调用继承的默认方法时，返回类型被推断为 `AnyRef`。
  - 局部委托属性与部分推断的委托属性读取类型为 `AnyRef`。
  - 泛型实参的具体类型推断不考虑命名实参的位置。
  - `AnyRef?`、接口与函数类型的值经 `== null` / `!= null` 比较后不作智能转换，`=== null` 则会。
  - 泛型类型的共享视图上，成员经空检查后同样不作智能转换（`t: Hold<Item?>`，`if (t.value != null) t.value` 仍为 `Item?`）。
  - `run { Cell(r).also { q -> q.v = r } }` 可以编译，但装载器以 `field_set register out of range` 拒绝。
- **Windows 待验收**：x64 Release 全量重建；`yk_tests`、M5 插件矩阵、`pure_aot_test` 与 `host_tests` 全部 14 组（常规与 `YK_GC_STRESS=1`）；VM 与 `ykdev` 的实际热替换及 AOT 文件 / 字节 / 混跑；ABI 27 `.ykn` 样本的冻结与拒绝用例；`host_tests_asan`；`tests/bench.ps1` 同机对照；ARM64 Release 交叉构建。未关闭 M6、未封存 `batch8`、未冻结 ABI、未启动 M6ex 或 M7。

### 第十三轮整改：共享泛型函数体热替换安全、`.ykb 10.0` 与第十二轮 Windows 收尾

以本地 Windows 主工作树 `19eb779`（Runtime ABI 28、`.ykb 9.0`）为基线，采用第十二轮方案一保守方向修复共享泛型函数体热替换 P0 漏洞，并补齐第十二轮全部 Windows 收尾验收。保持 `docs/LANG.md`、`docs/adr/` 与 `docs/proj/m6/reviews.md` 未改动，保留 `build/pr1-review/` 与全部既有冻结样本目录，停在未提交工作树等待独立复审。

- **问题根因与证明丢失位置**：
  - 复现路径（闭包入口与无 Lambda 的接口方法入口均存在）：v1 顶层 `held` 存放 `make<String, Item>` 返回的闭包或按 `Job` 接口持有的 `Worker<String, Item>` 实例，内部持有 `a: A`、`b: B`、`c: Cell<B>`，旧体执行 `c.v = b`；v2 将源码初始化改为 `<Item, Item>`；v3 再将共享执行体改为 `c.v = a`。v1→v3 直接替换或 v1→v2→强制 GC→v3 三步替换后，共享函数 `make$AnyRef_AnyRef`（及其嵌套闭包）与 `Worker$AnyRef_AnyRef.exec` 的物理类型、调用签名、字段/表示契约与捕获身份在相邻两版间完全一致，热替换被放行；存量 `held` 随后将 `String` 写入 `Cell<Item>`，声明返回 `Item` 的 `read()` 实际读出 `String`（`probe()` 返回 `99` 而非 `2`）。
  - 证明丢失分层：
    1. **前端类型检查**：泛型函数/类按新版出现的具体实例化组合检查（v3 仅有 `<Item, Item>`），在具体实例上 `A = Item` 与 `B = Item` 碰巧相同，因此 `c.v = a` 通过具体类型检查，但未校验“该赋值/传参/返回在**所有**可共享同一物理代码体的逻辑实例下是否按声明成立”。
    2. **共享规划与降级**：`hir_sharing.cpp` 仅对比当前模块内出现的具体实例，不感知历史上曾存活于宿主空间、而在新版源码中已被删去调用点的旧逻辑实例；产物中也没有表达“当前共享执行体依赖具体实例巧合”的证据位。
    3. **VM 兼容判定与 `ykdev`**：`vm_compat.c` 校验了结构、签名、表示契约、捕获来源与体哈希，但在旧版与新版共享体签名/捕获均一致时默认放行体更新；`ykdev` 的 `runSharedGenericVerifyProbes` 只重验跨模块导入记录的共享调用，无法覆盖同模块内已删除实例化点但仍有存量闭包或接口对象存活的路径。
- **核心设计（证据产生与消费）**：
  - **正式类型检查期的声明级 `SymType` 关系检查**（`ykc/frontend/typechecker.hpp`、`typechecker_modules.cpp`、`typechecker.cpp`、`typechecker_generics.cpp`、`typechecker_expr.cpp`）：
    - `SymTypeParamScope` 记录每个声明形参是否被当前实例擦除共享（`isErasedParam`）及其具体绑定（`concreteBindings`）；`FuncCheckState` 新增 `currentBodyUnproven`，并在进入/离开嵌套闭包（`checkLambdaExpr`）与局部函数（`checkLocalFuncStmt`）时独立保存/恢复，确保标记精准落在**实际执行不安全关系的函数/闭包条目**（而非只标外层工厂而漏掉旧闭包或方法入口）。
    - 当任意外层或当前作用域存在被擦除共享形参（`hasErasedSymParamInScope()`）时，在赋值、复合赋值、自增自减、变量与解构声明、调用实参/默认实参/`@MutablePointer`、闭包调用、接收者与扩展调用、数组/内联数组初始化、成员与委托字段初始化、各类 `return`（普通、带标签、非局部返回）与下标操作符处统一调用 `checkSymAssignRelation` / `checkExprSymRelation`。
    - 判定引擎 `isSymSubtype(src, dst)` 与 `symTypesEqual(a, b)` 严格依据声明与上界证明：允许同一声明形参（`A -> A`）、合法声明上界（`A: Base -> Base`）、已知空安全去空关系（`A! -> A`、`A -> A?`）、协变/接口继承链上溯（如 `ArrayList<A> -> List<A>`）与声明级非擦除形参展开（值类型特化形参）；**拒绝**仅因具体实参碰巧相等或上界相同成立的关系（`A -> B`、`Cell<A> -> Cell<B>`、`AnyRef -> A`、未证 `#unknown`/`#inst-dep` 来源，以及无上界 `<T>` 赋给非空 `AnyRef`——因 `canonicalArgument(Item?)` 同样映射到 `AnyRef`，旧实例 `<Item?>` 的 `null` 可进入共享体）。
    - 同期修正两处与声明精度相关的前端细节：`inferSymTypeArgs` 反向从父接口期望类型（如 `List<A>` 匹配 `ArrayList<T>`）推导时不再以 `Unknown` 覆盖已推出的已知形参绑定；`buildCompactArrayFromElems` 仅在显式元素声明或精确值类型时下传 `expectedType`，避免无声明元素数组用 `Unknown` 污染内层构造器来源。
  - **内联传播与函数级独立标志**（`ykc/frontend/hir.hpp`、`hir_inliner.cpp`、`lir.hpp`、`lowering.cpp`、`bytecode_emitter.cpp`）：
    - `HirFunction` 新增 `hasUnprovenBodyRelation`，`HirInliner` 跟踪 `m_activeHostFn`（含嵌套 `closureFunc` / `localFunc`），将展开的 Lambda 的未证体标记无条件传播到宿主，并在展开泛型内联函数且 `inlineOrigin` 含开放/未证键（`#tp:`、`#unknown`、`#inst-dep`、`#invalid`）时同步传播。
    - 降级与发射将其映射为独立字节码函数迁移标志 `YK_YKB_FFLAG_UNPROVEN_BODY (1u << 4)`（刻意与 `YK_YKB_FFLAG_UNPROVEN_CONTRACT` 分离，避免把“函数体更新无法证明安全”误当成“类型或表示契约无效”而破坏冷装载、无关更新与 B8-2 下游重验）。
    - `lowering.cpp` 新增 `finishOwnBodyHash`（`BodyAlphaCtx::skipNestedBodies = true`）供普通/成员函数计算 `migSelfBodyHash`（不含嵌套闭包/局部函数体；嵌套条目有各自独立标志与体哈希，`migOuterBodyHash` 仍保留完整外层体哈希）。这使得只修改内层已证闭包体而不改动外层未证函数体的合法编辑（如 `Z01 stored null comparison` 恢复）不再被误判为外层函数改体。
  - **VM 与 `ykdev` 共用消费**（`ykrt/vm/ykb_format.h`、`ykb_loader.c`、`vm_compat.c`）：
    - `ykb_loader.c` 更新函数 `mig_flags` 保留位掩码为 `0xE0u`。
    - `vm_compat.c` 在 `judge_funcs` 末尾（所有结构、签名与捕获检查之后，确保既定诊断优先级不变）统一检查 `func_body_update_unproven(ofn, nfn)`：当新版函数带 `YK_YKB_FFLAG_UNPROVEN_BODY`，且旧版未带该标志或 `ofn->mig_self_body_hash != nfn->mig_self_body_hash` 时，返回 `YK_VM_COMPAT_INCOMPATIBLE`（诊断 `"unproven shared generic body update on '<name>'"`），由直接 VM 热替换与 `ykdev` 同源在候选物化、构造与初始化前整批拒绝。
- **拒绝与放行边界**：
  - **放行**：
    1. 合法冷编译与冷装载（即使函数带 `UNPROVEN_BODY`，如 v3 冷装 `probe() == 2`）；
    2. 不改动带 `UNPROVEN_BODY` 函数自身体的无关安全编辑（`ofn` 与 `nfn` 均带标记且 `mig_self_body_hash` 相等）；
    3. 声明可证明安全的共享泛型改体（同形参 `A -> A`、合法上界 `Sub -> Base`、普通返回/算术/成员更新，存量闭包与接口对象直接执行新体）；
    4. `v1 -> v2`（仅删除 `<String, Item>` 调用点、保持安全体 `c.v = b`）允许并读到 `2`；
    5. 既有 Z01 三组、`collision`（`101 -> 1122`）、`Y01`、`X01`～`X03` 全部正例均无削弱（仅将两处基线测试辅助函数 `tests/unit/test_m6.cpp:3048,3112` 与 `tests/host/host_tests.cpp:5575` 中把无上界 `<T>` 传入非空 `AnyRef` 的 `filterMatch<T>` 显式修正为 `<T: AnyRef>`，以符合可空引用擦除共享的真实空安全边界）。
  - **拒绝**：
    1. 任何在共享泛型函数、类/接口方法、嵌套闭包、局部函数、内联辅助或内联 Lambda 中引入或修改依赖具体实例巧合的关系（`A -> B`、返回 `A` 作为 `B`、实参 `A` 传给 `B`、泛型实参 `Cell<A>` 传给 `Cell<B>`、反向 `AnyRef -> A`、无上界 `T -> AnyRef` 等），无论 `v1 -> v3` 直接更新还是 `v1 -> v2 -> GC -> v3` 经中间版本过渡，直接 VM 与 `ykdev` 均整批拒绝；
    2. 声明本就触发特化的形态（如接口上界特化 `<A: Sub, B: Base>`、局部匿名对象 `object : Job`、`null` 赋给 `Cell<A>`）继续由既有 `hir_sharing` 特化与静态删除检查拒绝，不弱化原有防线。
- **版本决定与旧产物冻结（B8-11）**：
  - `.ykb 9.0` 产物不包含 `YK_YKB_FFLAG_UNPROVEN_BODY`，且 `mig_self_body_hash` 含义不同；若允许旧 `.ykb 9.0` 进入新 VM，热替换时缺失标志位会被误信为已证体更新。因此按 B8-11 将 `YK_BYTECODE_MAJOR_VERSION` 由 `9` 升至 `10`（`.ykb 10.0`），冷装载与热替换在 8 字节头部阶段拒绝 `.ykb 9.0` 及更早版本。
  - AOT 原生模块（`.ykn`）不参与热替换，本轮未改动对象内存布局、运行时函数表或 `.ykmeta` 结构，故 **`YK_RUNTIME_ABI_VERSION` 维持 `28`**（不机械联升无关 ABI；Compiler ABI `1`、Dev ABI `1`、Plugin ABI `7`、`.yklib` 格式 `1` 均不变）。
  - 改动生成端前由未改动 `19eb779` 的 Windows x64 Release `yani.exe` 实地编译并冻结 [`tests/fixtures/legacy_m6_rv10/`](../../../tests/fixtures/ykb9_shared_body/README.md)（4 份源码 + 4 份 `.ykb 9.0` 及 SHA-256）；同期完成第十二轮 Windows 收尾，将 `f0abbed` 真实编译的 6 份 ABI 27 x64 `.ykn` 样本（经 SHA-256 核对）补入 [`tests/fixtures/legacy_m6_rv9/`](../../../tests/fixtures/ykb8_abi27_origins/README.md)，并在 `tests/host/batch7r_artifact_tests.cpp` 补齐全部文件+内存双路径冷装载与热替换拒绝回归。
- **修前失败与修后通过实测（Windows x64 Release，日志位于 `build/r13-work/`）**：
  - **修前复现**（`19eb779` 基线 + 正式 `hotswap-b` 矩阵，`build/r13-work/before-fix-hotswap-b.log`）：`closure` 与 `interface` 的 `v1 -> v3` 及 `v1 -> v2 -> GC -> v3` 在直接 VM 与 `ykdev` 下均误放行并读出 `probe() == 99`（反例触发类型污染）。
  - **修后正式回归**：
    - `tests/host/hotswap_b_tests.cpp` 新增 `runR13SharedGenericBodySafetyMatrix()`：覆盖 `closure` 与 `interface` 两组入口 × (`v1 -> v3` 直接 + `v1 -> v2 -> 强制 GC -> v3` 三步 + 拒绝后合法恢复 + `v3` 冷装 `probe() == 2` + `v3` 无关安全编辑放行 + 声明安全改体旧对象执行新版 + `invalid` 独立编译报 `expected Item, got String`) × (直接 VM 与 `ykdev` 同源英文原因、旧值、代数与候选零初始化副作用) × (常规与 `YK_GC_STRESS=1`)；另覆盖返回流向、泛型参数/接口方法、内联辅助与内联 Lambda、局部函数、匿名对象、上界 `Sub -> Base` 正例、`AnyRef` 反向拒绝、`Cell` 不变性、实例化顺序无关、闭包调用、可空 `null` 与无上界 `T -> AnyRef`、以及 B8-2 跨模块共享泛型依赖。修后 `host_tests --only-hotswap-b` 为 `[hotswap-b] matrix failures: 0`。
    - `tests/host/batch7r_artifact_tests.cpp`：新增 6 份 ABI 27 `.ykn`（文件+内存）与 4 份 `.ykb 9.0`（冷装文件/内存 + 热替换）拒绝测试，`[batch7r] artifact failures: 0`。
    - `tests/unit/test_m6.cpp`：新增 `m6_r13_unproven_body_flag_and_compat_plan`（验证真实 `.ykb 10.0` 标志位与 `ykvm_compat_build_plan` 判定），并更新版本断言为 `10.0`（含 `9.0` 历史拒绝、`11.0` 未来拒绝、`10.99` 次版本拒绝）。
  - **全量回归与静态检查（同一最终源码，Windows x64 Release）**：
    - `xmake build -j 4`（含构建期 `ykrt_core` 符号隔离检查）：退出码 `0`。
    - `xmake test-all` 常规与 `YK_GC_STRESS=1`（`build/r13-work/test-all-normal.log`）：M5 插件矩阵、`yk_tests`（`unit 123/123`、`cases 62/62`，VM + AOT 文件/字节）、`pure_aot_test`、`host_tests`（全部 14 组含 `batch7r` 七组与 `hotswap-b`）双模式全部退出码 `0`、0 失败。
    - ASan（`host_tests_asan`，插桩覆盖 `ykrt_core`、`ykrt_vm`、`ykdev` 与 `tests/host`，**不含 `ykc.lib`**）：单进程一次性执行通过至 `[batch7r] dev failures: 0` 后在 `hotswap-b` 处触发 Windows ASan 内部提交上限（`TwoLevelMap` / `StackStore`，`error code: 1455`，此前零错误报告）；在 `ASAN_OPTIONS=quarantine_size_mb=8:thread_local_quarantine_size_kb=32:malloc_context_size=1` 下分进程运行全部 8 个分组（`--only-main`、`--only-batch2`～`--only-batch5`、`--only-batch7`、`--only-batch7r`、`--only-hotswap-b`），全部退出码 `0`、0 失败、零 ASan 报告（日志 `build/r13-work/asan-*.log`）。
    - 严格头文件与符号隔离（`build/r13-work/headers-and-symbols.log`）：C11 严格 `-std=c11 -Wall -Wextra -Wpedantic -Werror` 检查 `c_header_check.c` 与 `c_aot_header_check.c` 均为 `exit=0`；C++20 SDK 头检查全包含 `include/yaniko/*` 为 `exit=0`；x64 与 `aarch64` freestanding 头检查均为 `exit=0`；`llvm-nm -u` 确认 `ykrt_core.lib` 零 `ykrt_vm`/`ykc`/`ykdev` 引用、`ykrt_vm.lib` 零 `ykc`/`ykdev` 引用、`ykc.lib` 零 `ykvm` 引用。
    - ARM64 Release 交叉构建（`build/r13-work/arm64-build.log`）：`xmake f -p windows -a arm64 -m release -y` + `xmake build -j 4 yani yani_host ykimage_support` 通过，`build/windows/arm64/release/bin/yani.exe`（`5675520` 字节）、`yani-host.exe`（`305152` 字节）及 x64 `yani.exe` 交叉生成的 `build/r13-work/std_arm64_out/std.ykn`（`1284096` 字节）PE 机器字段均为 `0xAA64`；`std.ykb` 头部确认为 `v10.0`；验证后已恢复 x64 Release 配置（`RESTORE_X64=0`）。**ARM64 真机未实跑。**
    - 格式与差异：`xmake format-check`（151 文件）通过、`git diff --check` 无输出。
- **同机性能对照（`tests/bench.ps1`，Windows x64 Release，3 进程中位数，ms；基线 `19eb779` 日志 `build/r13-work/bench-base.log`，改后两轮 `bench-after-1.log` / `bench-after-2.log`）**：

| 指标 | 基线 `19eb779` | 改后 Run 1 | 改后 Run 2 | 说明 |
| --- | ---: | ---: | ---: | --- |
| VM `math` (100k) | 1.9556 | 1.9420 | 1.9143 | 持平 |
| VM `call` (100k) | 4.9379 | 4.9230 | 4.9836 | 持平 |
| VM `alloc` (100k) | 9.6590 | 9.3661 | 9.4949 | 持平 |
| GC `10000` (80% 活, 50% Wrapper) | 0.0904 | 0.0807 | 0.0834 | 持平，存活/堆字节不变（`320000` / `426352`） |
| 编译 `warm-check` | 34.2391 | 33.9566 | 33.8376 | 持平（声明级 `SymType` 关系核验无显著开销） |
| 编译 `warm-contract` | 0.6706 | 0.6627 | 0.6700 | 持平 |
| 编译 `warm-lower` | 3.1791 | 3.9703 | 4.0238 | `+0.82 ms`，来自普通/成员函数拆分 `finishOwnBodyHash` 计算 `mig_self_body_hash` |
| 编译 `warm-bytecode` | 0.7439 | 0.7292 | 0.7526 | 持平 |
| 编译 `scale128-warm-check` / `contract` | 50.7812 / 0.5173 | 50.0286 / 0.5122 | 50.5474 / 0.5124 | 持平（`scale128-warm-lower`: `2.4501 -> 3.0841 / 3.0890`） |
| 编译 `exports-warm-check` / `contract` | 34.0338 / 0.7977 | 33.4315 / 0.8062 | 33.5000 / 0.7723 | 持平（`exports-warm-lower`: `1.4968 -> 1.8485 / 1.8525`） |
| 峰值工作集 `warm-peak` (MiB) | 29.29 | 29.21 | 29.27 | 持平 |
| 峰值工作集 `scale128-warm-peak` (MiB) | 30.25 | 30.28 | 30.27 | 持平 |
| 外部 Clang / LLD | 230.31 / 43.11 | 231.28 / 47.21 | 225.60 / 41.91 | 持平 |

- **残余风险、未验证项与被忽略样本路径**：
  - **保守能力边界（非漏洞）**：方案一对所有无法仅凭声明证明的共享泛型体关系一律保守标为 `YK_YKB_FFLAG_UNPROVEN_BODY`，因此即使某次更新中空间内碰巧不存在冲突的旧逻辑实例，只要改动该未证函数体仍会拒绝热替换（冷装与未改该体的无关更新仍放行）；若某次更新需要支持带未证关系的共享体热替换，需改为方案二（跨版本实例集追踪），当前暂不引入。
  - **基线既有未改问题**：第十二轮记录的与本 P0 无关的基线缺陷（如部分 `inline fun` 直接对参数字段写入引发 `field_set register out of range`、Clang 求值顺序、委托到泛型接口等）本轮遵循边界未扩展修改。
  - **未验证项**：ARM64 真机未实跑（仅完成 Release ARM64 交叉构建与 PE `0xAA64` 核验）；`host_tests_asan` 不插桩 `ykc.lib`，且受 Windows ASan 提交上限影响需在 `malloc_context_size=1` 下按 8 组分进程跑通。
  - **被 `.gitignore` 忽略的新冻结样本路径（提交时须 `git add -f`）**：
    - `tests/fixtures/legacy_m6_rv10/closure_v1_v9_0.ykb`
    - `tests/fixtures/legacy_m6_rv10/closure_v3_v9_0.ykb`
    - `tests/fixtures/legacy_m6_rv10/interface_v1_v9_0.ykb`
    - `tests/fixtures/legacy_m6_rv10/interface_v3_v9_0.ykb`
  - 停在未提交工作树等待独立复审，未提交/推送 Git，未关闭 M6、未封存 `batch8`、未冻结 ABI、未启动 M6ex 或 M7。

### 第十四轮整改：共享函数跨边界的类型要求与 `.ykb 11.0`

- 施工起点为 `34d5e32`。先在宿主矩阵加入 paired、relay、extra，原实现常规运行 84 条断言失败。VM 与 ykdev 错误放行且执行了候选初始化。工作树快照、失败日志与前后性能采样放在 `build/r14-work/`。旧版真实产物与摘要见[样本目录](../../../tests/fixtures/ykb10_forwarding/README.md)。
- **不变量**。共享入口必须对历史实例成立。新入口须独立可证。既有入口若仍带条件，只能保留原有执行体、调用输入及条件，或更新到完全可证的实现。不能用当前源码中的实例集合证明安全。连续成功更新逐次保留或消解前提，不能在消解之后重新增加前提。VM 与 ykdev 在候选执行前共用这一判据。
- **paired**。正式赋值检查留下 `relay.X <: relay.Y`。把两者同时换成 `Worker.B` 后，声明级子类型判据证明 `B <: B`，因此可以改 `run` 的返回值。换为 `A, B` 则留下 `A <: B`，两个独立的 `AnyRef` 上界不能证明它。即使中间版只构造 `Worker<Item, Item>`，旧 `Worker<String, Item>` 仍可达，故拒绝。转发时重复同一代换，已知上界、可空性和不变位置沿用正式判据。按声明身份同时替换，不以类型参数名字或物理参数相等推断。
- **收敛**。内联前以实际 HIR 建反向边，局部条件入队，按驻留类型对去重。先用后定义和环均先收齐边再求最小闭包。每个入口至多 64 对，每对最多 256 个展开类型节点。超限沿反向边传播不可复用状态，不能用截断的条件准入。固定预算下，队列传递次数为 O(64 × (入口数 + 边数))，单次另计符号代换、上界检查和作用域恢复成本。边数包含构造到相应接收者方法的关联。
- **执行边界**。闭包及局部声明既独立核对，也把前提带回创建环境。函数引用通过适配体关联目标。普通闭包调用与接口槽调用沿用绑定环境、签名和实参证明，接收者构造处考虑由所属类型参数决定的方法前提。不能给出直接代换的跨模块共享调用保守保留调用方限制，定义方仍须通过独立入口检查，保留 B8-2 重验与 AOT 导入边界。新增未证实现即使只有安全调用点也会拒绝。无可用逻辑输入的未证调用、带独立泛型实参的动态分派及超预算入口可能连无关编辑也要重建空间。
- **产物**。沿用未证体标志与 64 位指纹槽，未证入口将规范排序的条件和逻辑调用输入混入自身指纹。零指纹禁止沿用。相同源码不足以证明条件相同，未知关系也不能经代换消解。10.0 没有传递证据，故按 B8-11 提升至 11.0。AOT 映像和宿主布局不变，运行时 ABI 仍为 28。沿用现有指纹的碰撞风险，未把它用作不可信字节码的安全校验。
- **Windows 终验**。x64 Release `xmake build -r -j 10`、`xmake test-all` 全部通过。首次运行遇到沙箱临时路径长度与大小写差异，改用工程内短临时目录后完整重跑，未改相关断言。常规及 `YK_GC_STRESS=1` 均通过 M5 插件、123/123 单测、62/62 VM 与 AOT 文件和内存用例、纯 AOT 与全部宿主测试。三组反例直达与中间版强制 GC 两条路径均冷装 2、拒绝后仍为 2、未执行候选初始化、可继续更新。paired 的非法冷编译被拒，安全改体和新增可证 helper 均从 2 变为 9。跨模块 relay 两端、间接调用、转发换位、未改外层与递归环通过。原矩阵保留。
- ASan 使用 `quarantine_size_mb=8:thread_local_quarantine_size_kb=32:malloc_context_size=1`，单进程跑完全部宿主分组，零报告。插桩覆盖 core、VM、ykdev 和宿主测试，不含 ykc.lib。严格 C11、C++20 SDK、freestanding、core 符号隔离、format-check 与 diff 空白检查通过。ARM64 Release 交叉构建及标准库 AOT 均核对 PE 机器码 `AA64`，未上真机。详见 `build/r14-work/final.log`、`final-build.log`、`arm-final.log`。
- **代价**。同机 `tests/bench.ps1` 三进程中位数，时间单位 ms，峰值为字节。两轮的临时目录及沙箱环境不同，微小差值不能归因到单个改动。

| warm 场景 | check 前 → 后 | contract 前 → 后 | lower 前 → 后 | 峰值前 → 后 |
| --- | --- | --- | --- | --- |
| 常规 | 37.111 → 36.530 | 0.697 → 0.709 | 4.476 → 4.424 | 30,691,328 → 30,973,952 |
| scale128 | 54.261 → 52.479 | 0.529 → 0.534 | 3.275 → 3.417 | 31,653,888 → 32,063,488 |

另以编译器 CLI 冷编译 8、32、64 层转发链，每项三次中位数分别为 58、62、74 ms，末端回到首函数组成环后为 56、62、77 ms。包含进程启动与文件读写，未单独计时传播阶段。

上述全量终验和性能数据来自送审版。[第十四轮整改复审](./reviews.md#第十四轮整改复审)已通过，内联修正及修后复验范围见该记录。M6 待整体收尾验收。

### 收尾同版终验

基于 `f4369e8`，含第十四轮复审的单层与多层内联修正。旧分组与路径保留在历史记录中，当前入口见[测试指南](../../../tests/README.md)。原事务 ASan 小程序的两项回滚场景由 `transactions` 组直接执行。保留故障注入专用编译配置，插件诊断仍核对声明位置。旧产物十组共 100 个文件逐份核对，所有原始字节及已有摘要一致。

- Windows x64 Release 干净副本运行 `xmake test-all -P .` 返回 0。常规和 GC 压力各通过插件 1,216 次检查、单测 123/123、双后端 63/63（含文件和内存）、纯 AOT 和完整宿主。主段及 17 组还在单进程 ASan 下通过。插桩覆盖宿主测试、core、VM 与开发服务，编译器静态库未插桩。沿用第十四轮的 ASan 内存选项。
- 严格 C11、C++20 全部公开头、双架构 freestanding、符号依赖与格式检查通过。编译器使用 core 的包校验入口，不依赖 VM 或开发服务。ARM64 Release 交叉构建的两个 CLI 与标准库映像均为 AA64，未上真机。已恢复 x64 Release。
- 与基线同机交错采样，每版两轮，取各轮三进程中位数的均值。常规 warm-check 35.15 → 35.19 ms，scale128 为 51.17 → 51.76 ms，后者共享证明 32.56 → 33.04 ms。两组峰值变化不超过 0.2%，VM 调用约 +1.1%，分配约 −0.1%，万对象 GC（80/50）约 −1%。64 层转发和成环样本各三次冷编译中位数为 67.57 → 68.28、67.41 → 68.71 ms，含启动与文件读写。

**第十二轮遗留项**。共享泛型跨函数更新的阻塞问题按第十四轮复审结论处理。另修正 `when` 分支实参求值顺序与局部函数实参降级期间容器扩容导致的引用失效，新增[双后端用例](../../../tests/cases/functions/local_lambda_when.yk)。该例覆盖相关路径，不保证在所有旧工具链上触发故障。

基线与收尾送审版均复现内联 `Cell(r).also { q -> q.v = r }` 嵌套在 `run` 时 VM 装载拒绝，以及泛型接口委托漏认实现、默认方法返回值推断成 `AnyRef` 导致编译失败。其余委托属性、命名实参与智能转换问题沿用第十二轮记录，未逐项重验。共同构建身份、符号化模板和统一实例化仍属 [M6ex](../m6ex.md)。

上述终验数据对应复审小修前的送审版。[独立收尾复审](./reviews.md#独立收尾复审)修正了内联形参写入，并确认默认方法的参数检查也受影响，可在冷运行中读出错误类型。M6 暂缓签收。

### 泛型接口成员的调用契约

在 `976b3af` 重建后单独运行复审材料，VM 和 AOT 均有四例把 String 写入 Item。普通类只登记了继承的函数 ID，泛型类视图另行解析声明，方法引用又直接读取共享函数的物理类型。委托还把具体接口和规范实例混作同一层的声明，递归实例化时同一组实参可能产生重复视图。

- 接口成员的形参属于声明接口。实现类沿直接接口及其父接口取得唯一的声明视图，保留声明槽与派发槽的区别。共享函数 ID 只在接收者视图内索引参数和结果。重载、调用和引用都使用这份代换结果，默认体在声明环境中检查。委托转发在实现类环境中表达符号签名，派发仍使用委托字段对应的接口及其槽。
- 源码依赖按同一规则选择成员，分派表由所属模块生成。对外逻辑签名和闭包适配器按接收者实参检查，执行目标、类型见证与调用布局沿用既有规则。没有修改第十四轮传播或 B8-14 更新判据。
- 按 B8-11 升至字节码 12.0、运行时 ABI 29。[真实旧产物](../../../tests/fixtures/ykb11_abi28_interface/README.md)已把错误调用编入执行体，装载端无法从共享物理签名还原调用点的静态类型。拒绝旧字节码的冷装载与热替换、旧映像的冷装载。标准库、依赖与宿主须匹配重建，实验包须重新打包。编译器、开发服务、插件 ABI 与包格式未改。
- [泛型单测](../../../tests/unit/test_generics.cpp)覆盖错误实参、错误期望类型、覆写、委托冲突和跨模块源码实调。[双后端用例](../../../tests/cases/oop/interface_member_views.yk)核对实际写入、逻辑结果、形参换位、属性转发、同名重载及嵌套和可空类型。复审材料 14 例各跑 VM 与 AOT，非法调用 18 次均因 Item 与 String 不匹配退出 101，合法运行 10 次结果符合预期。

首次全量运行在宿主编译 `vm_peer` 时暴露了导入缺口。过滤依赖的非公开成员会遗漏已占槽的覆写。现保留覆写参与成员选择，消费方仍受使用点可见性检查。跨模块回归同时验证不可访问的覆写不回退到公开默认体。以下数据只取修后重建版本。

同机 x64 Release 运行 [bench.ps1](../../../tests/bench.ps1)，每版一轮，取三个进程中位数。下表为预热后数据，耗时用毫秒，峰值工作集用字节。单轮采样不用于推断稳定的性能差异。

| 场景 | 检查 | 契约生成 | 峰值工作集 |
| --- | --- | --- | --- |
| 常规 | 36.932 → 36.016 | 0.688 → 0.710 | 30920704 → 30830592 |
| exports | 35.186 → 35.729 | 0.776 → 0.783 | 30945280 → 30875648 |
| scale32 | 30.920 → 31.681 | 0.405 → 0.404 | 30945280 → 30875648 |
| scale128 | 53.639 → 53.037 | 0.524 → 0.526 | 32100352 → 31936512 |

scale128 的共享证明为 34.347 → 33.851 ms，均为 1 个共享实例、0 个特化实例。

Windows x64 Release 干净重建后，`xmake test-all -P .` 退出 0。常规及 `YK_GC_STRESS=1` 各通过插件 1,216 次检查、单测 125/125、双后端 65/65（文件及内存）、纯 AOT 和完整宿主。宿主主段与 17 组也在单进程 ASan 下通过，沿用第十四轮内存选项，插桩覆盖宿主、core、VM 与开发服务，不含 ykc.lib。三次宿主运行均通过旧产物拒绝和共享泛型热替换矩阵。

严格 C11、C++20 公开头、双架构 freestanding、静态库符号隔离、`xmake format-check` 和 `git diff --check` 通过。ARM64 Release 交叉构建的两个 CLI 和标准库映像均核对为 AA64，未上真机。已恢复 x64 Release。[独立收尾复验](./reviews.md#接口整改与独立收尾复验)通过，见[签收记录](../m6.md#签收)。
