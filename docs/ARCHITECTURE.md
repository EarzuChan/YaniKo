# YaniKo 架构

YaniKo（源文件后缀 `.yk`，命令行工具 `yani`）是一门面向 Windows 原生轻应用的静态强类型可嵌入编程语言，支持 Windows x64 与 ARM64。YaniKo 代码不独立成程序，而是永远运行在**宿主**里：

- **宿主（Host）** = 一个原生程序（如 D3D11 声明式 UI 引擎，或 `yani` 自带的壳）+ 进程内一份 `ykrt` 运行时代码。
- **空间（Space）**：运行时状态的单位。一个空间有自己的 GC 堆、顶层变量与 `object` 单例、已加载模块表；一个进程可以有多个空间。空间只是宿主层面的概念，YaniKo 代码感知不到。
- **开发期**：宿主把源码编译为字节码（`.ykb`）解释执行，支持毫秒级热替换。
- **发布期**：YaniKo 代码转译为 C11，经外部 Clang + `lld-link`（Windows-MSVC target）编译链接为零系统导入的原生模块映像 `.ykn`（dll 格式，不含运行时与 CRT，只能由 ykrt 装载；可装进 `.yklib` 分发），由宿主在运行时从文件或内存字节装进空间（M3 起，此前为宿主构建时静态链接的 `.lib`；M4ex 起由 MSVC 切至 Clang/LLD，见 [B6-1](./adr/batch6/1：构建系统与AOT工具链转轨xmake与Clang-LLD.md)）。YaniKo 不产出独立的 `.exe`，`.ykn` 也不是供任意程序调用的普通 dll。

两种形态可在同一宿主进程内混跑（如核心库用 AOT、业务代码跑解释器），模块之间不论形态都可互相依赖（M4 起）。语言本身的语法与语义见 [LANG.md](./LANG.md)；分层与部署形态的取舍见 [B1-9：组件分层、空间与部署形态](./adr/batch1/9：组件分层、空间与部署形态.md)，模块映像与跨模块链接见 [B3-4：原生模块映像与空间导入表](./adr/batch3/4：原生模块映像与空间导入表.md)。

## 组件

| 目录 | 职责 | 对外头文件 |
| --- | --- | --- |
| `ykrt/core/` | 运行时核心（C11）：空间、全部公开入口的线程门禁、空间级宿主上下文槽与带载荷原生绑定（`space.c`）、宿主导出函数句柄与强签名调用契约（`host_call.c`）、跨界类型签名的结构化表示及其共用的 ABI 布局与值核验（`type_sig.c`）、宿主类型绑定登记与装载前后双向核对（`host_types.c`）、热替换事务的核心侧记录（本批宿主绑定转正或失效、事务内延后释放，`hot_swap_txn.c`）、类成员按接收者所属实例执行的实例解析（`member_route.c`）、`.ykn` 双路径模块映像装载（握手前核对 `.ykmeta` 映像元数据）与零 CRT 支持对象（`pe_loader.c`、`image_support.c`、`image_meta.h`）、映像与每次装载实例分离（实例号、实例本地类型描述符副本、失败实例永久隔离与退役实例回收，`module_instance.c`）、`.yklib` 容器及内嵌 `.ykb` / `.ykn` 版本与身份校验和提取（`yklib_loader.c`）、热替换候选视图的存量堆迁移撤销日志与 AOT 导入路由快照（`hot_swap_support.c`）、非移动标记-清除 GC 与 `YkString` / `YkClosure` / `YkTypeDesc` 动态分派、`NativeHandle`、纯值 `Array<T>`、复合值根、宿主闭包，以及按真实可达性标记并在清扫与宿主清理之后物理回收退役 VM 版本和失败 AOT 实例（`gc_string.c`）、Dragon4 统一数值格式化（`format.c`）、宿主类型与 `@Native`（函数及顶层 `val`）初始化前双向契约校验与三阶段装载、`@External` 空间开关与 DLL 解析、512 槽只读静态原生回调短桩池与 x64/ARM64 汇编分发（`callback_trampoline.c`）、`panic` 源码栈回卷与 `panic_hook`。纯 AOT 宿主只需要它 | `runtime.h`、`bind.h`（C11 声明式绑定宏）、`aot.h`（供生成 C11/VM 使用）、`bind.hpp`（C++20 绑定 DSL） |
| `ykrt/vm/` | 字节码层（C11）：`.ykb` 加载与完备节边界/无环值类型/逐指令结构校验（`ykb_loader.c`）、非移动块帧栈非递归寄存器解释器、执行版本头与折叠转发、VM 根与版本可达性扫描回调、闭包进入蹦床、`@External` 解释器固定形状调用桩（`vm.c`、`vm_internal.h`）、与 `ykdev` 共用且不接触空间的热替换静态兼容判定器（`vm_compat.c`），以及安全点多模块热替换的一致候选执行视图与可逆路由事务（`vm_hotswap.c`）。通过 `yk_vm_install` 向 core 注册，不链接时 core 照常工作 | `runtime.h`（同一头文件，`yk_vm_install` 可选） |
| `ykc/` | 编译器（C++20）：基础类型布局与 `yaniko.module.yaml` 清单解析（`common/`）、多文件词法/语法/Typed HIR 检查、内联展开、双宇宙泛型实例化（值类型特化、引用类型共享与按需 `TypeWitness`，见 [B3-5](./adr/batch3/5：泛型值类型特化与引用类型共享.md)、[B8-1](./adr/batch8/1：引用泛型函数按需类型见证与共享规则.md)）、细粒度跨模块契约指纹与宿主契约表（`frontend/`）、共用 CFG LIR 降级（`lowering/`）、符号编码 + `.ykb` + C11 生成（`backend/`）、无源码 `.yklib` 归档序列化与消费（`yklib_archive.cpp`）；Typed HIR 插件宿主 | `compiler.h`、`plugin.h` |
| `ykdev/` | 开发期热更新编排（C++20）：可选的 Win32 目录监视、后台线程调用 `ykc` 增量重编译、精确兼容性判定（静态部分调用 `ykrt/vm/vm_compat.c`，另有共享泛型重验与嵌入依赖联动重编）、候选的请求序号 / 基础代数 / 空间热替换代数身份核验、诊断通知，以及宿主安全点 `yk_dev_poll` 提交替换（`dev_session.cpp`）；仅测试链接的同步钩子见 `dev_test_hooks.hpp` | `dev.h` |
| `std/` | 标准库模块 `std`（`.yk` 源码）：M1~M3 为内置合并的过渡 `std/prelude/Prelude.yk`；M4 起为独立一等模块（随 SDK 产出 `std.ykb` 与 `std_<arch>.ykn`，根 `namespace std` 自动导入、`std.<领域>` 显式导入，见 [B5-2](./adr/batch5/2：std独立模块、两层命名空间与Boxed改名.md)） | — |
| `cli/` | `yani.exe`（`main.cpp` + `discovery.cpp` + `local_config.cpp` + `llvm_toolchain.cpp`，含 `ykdev` + `ykc` + `ykrt_vm` + `ykrt_core`；`run` / `run --watch` / `build` / `pack` / `test`、`yaniko.local.yaml` 读取、四级 Clang/LLD 探测与零 CRT `.ykn` 链接）与 `yani-host.exe`（`host_main.c` 最小 `.ykb` / `.ykn` / `.yklib` 宿主壳，经公开 `runtime.h` 装载运行） | — |
| `tests/` | 单元测试（`unit/`）、双模一致性 `.yk` 用例（`cases/`、`runner/`，覆盖 `.ykb` 与文件/字节 `.ykn`）、独立输出目录原生测试 DLL（`ext_dll/`）、纯 AOT 仅链 `ykrt_core` 测试（`pure_aot/`）、纯 C11 头文件检查（`c_header_check.c`、`c_aot_header_check.c`、`c_aot_image_header_check.c`）与纯 C11 / C++20 双宿主多空间、双向契约校验、`@Native val`、`NativeHandle`、`@External` 与 `NativeCallback`、AOT↔VM 混跑、热替换、`.yklib` 无源码消费及 PE/ACG 测试（`host/`） | — |

所有对外头文件位于 `include/yaniko/`（含纯 C11 接口 `runtime.h`、`bind.h`、`aot.h`、`compiler.h`、`plugin.h`、`dev.h` 及叠加在 `runtime.h` 之上的 C++20 仅头文件模板 `bind.hpp`）。

构建目标（`xmake.lua`，默认 `clang-cl` 工具链并自动导出 `compile_commands.json`）：`ykrt_core`、`ykrt_vm`、`ykimage_support`、`ykc`、`ykdev`、`yani`、`yani_host`、`yk_std_modules`、`c_header_check`、`c_aot_image_header_check`、`yk_ext_test`、`yk_ext_iso_a`、`yk_ext_iso_b`、`yk_plugin_*`、`yk_bench`、`yk_tests`、`pure_aot_test`、`host_tests`，以及自定义任务 `format-check`、`test-all`。

## 当前编译与运行路径

```mermaid
flowchart LR
    SRC[".yk 源码 / 依赖源码或 .yklib"] --> FE["词法、语法与依赖契约加载"]
    FE --> TC["类型检查、按需实例化与声明合成"]
    TC --> HIR["逻辑 HIR、模板变换与实例归属"]
    HIR --> INLINE["内联展开与全量校验"]
    INLINE --> CONTRACT["模块与宿主契约定稿"]
    CONTRACT --> LIR["共用 CFG LIR"]
    LIR --> BC["字节码 (.ykb)"]
    LIR --> C11["生成 C11 源码"]
    C11 --> LLVM["Clang + lld-link\n(Windows-MSVC target)"]
    LLVM --> YKN["模块映像 (.ykn)，每架构一份"]
    CONTRACT --> PACK["预编译契约包 (.yklib)"]
    BC --> PACK
    YKN --> PACK
    PACK -->|"提取装载或下游无源码编译"| HOST
    YKN -->|"运行时装载（文件 / 字节）"| HOST
    BC -->|"运行时加载 / 安全点热替换"| HOST
    subgraph HOST["宿主进程（一份 ykrt 代码）"]
        S1["空间 A：堆 + 顶层状态 + 模块表 + 导入表"]
        S2["空间 B ..."]
    end
```

## Typed HIR 变换边界

[前端流水线](../ykc/frontend/hir_pipeline.cpp) 由正式编译、测试及基准共用。函数模板关联已检查的函数实例，类型模板关联本模块的类型实例及共享视图。未使用的泛型沿用原有诊断时机。

类型引用由正式类型检查器绑定。嵌套声明按所有者路径登记，外层泛型无须实例化。可复用体保留类型操作的目标、表达式结果和逻辑实参，按声明所在模块、命名空间、所有者及递归实参编码。模板占位符按所属声明中的位置区分。隔离检查只向本次构建传递与类型表无关的绑定结果，插件改写后随整模块检查重建。调用 ABI 和布局继续使用物理类型签名。

未注册插件时跳过插件宿主。[有序 Pass](../ykc/frontend/hir_logical.cpp) 按源码声明访问模板。依赖类型实参的结果保留候选和待定状态，具体实例重新决议。改动后保守重建整个检查上下文。M5pre 的按源码区间替换仅用于旧回归。展开前的模板快照单独校验，普通遍历只沿当前函数体的所有权边，符号引用另查。[函数体指纹](../ykc/frontend/hir_fingerprint.cpp) 使用展开前的符号化表达式和声明级改写，排除位置、实例号与句柄。源码 Token 摘要另存。

公开的非内联泛型函数由定义方隔离试检全共享实例。合法的共享实例由定义方导出，试检失败不改变未使用模板的诊断时机。引用类型参数仅在绑定后调用图实际需要运行期类型判定（`is` / `as` / `as?`）时按需追加内部 `TypeWitness` 隐藏参数以维持共享（签名契约编码逻辑类型参数槽与派生规则，见 [B8-1](./adr/batch8/1：引用泛型函数按需类型见证与共享规则.md)）；值类型实参、重载绑定分歧或复合见证需求由使用方特化生成。

```mermaid
flowchart TD
    T["逻辑 Typed HIR：已解析的声明、调用与模板"] --> P["插件按声明顺序改写模板"]
    P --> V["校验改动及受影响的引用"]
    V -->|通过| S["保留变换后的公开泛型与内联模板"]
    T -->|空变换| S
    S --> G["确定泛型实例与归属"]
    G --> I["内联展开"]
    I --> F["全量 HIR 校验"]
    F --> C["模块契约定稿"]
    S -->|展开前的模板| C
    C --> L["共用 CFG LIR"]
```

[C11 接口](../include/yaniko/plugin.h) 的借用数据限当前线程与当前 Pass。编译进程只应加载受信任的插件。详细验收范围见 [M5 记录](./proj/m5.md)。

- **插件宿主**位于 `ykc`。CLI 加载的 DLL 与嵌入宿主注册的 Pass 共用 C11 接口和校验路径。插件处理逻辑 HIR，不依赖所选后端。运行时无需加载编译器插件。
- **模板绑定**由正式检查器记录声明、候选与依赖状态。逻辑视图和跨模块摘要读取这些事实。模板以独立占位符检查所有者、方法和初值。每个声明只在自身及所有者的类型实参下检查，不继承触发检查的实例环境，绑定事实与首次触发者和检查顺序无关。默认实参在声明环境中解析，在调用方生成求值代码。[共享证明](./adr/batch7/8：共享证明与相等性依赖.md) 比较具体实例与规范候选的 HIR，沿调用及构造依赖传播特化需求。共享代码仍由定义模块提供。
- **分派**沿用对象头指向的描述符。仅因方法绑定差异生成的分派实现共用运行时类型身份，动态相等比较还须通过相等性兼容键检查，见 [B7-7](./adr/batch7/7：泛型绑定与分派描述符.md)。
- **变换职责**由插件指定变换意图、隐藏参数来源与传播规则，编译器维护函数身份、调用、捕获、分派和实例的一致性。直接改写实现签名，不保留旧签名包装入口，接收器保留专用槽，隐藏参数位于首个源码实参之前。函数引用在创建时绑定上下文，两种传播配置的引用调用都读取该捕获。见 [B7-4](./adr/batch7/4：逻辑签名、隐藏参数与直接签名变换.md)。
- **跨模块边界**由定义方提供最终调用契约和已改写的可复用模板。分开编译时，`yk_compile_linked` 按依赖顺序借用定义方编译结果并核对源码，无源码消费 `.yklib` 时通过 `yk_compile_module_with_yklibs` / `yk_compile_linked_with_yklibs` 直接反序列化公开契约、展开前模板与插件变换计划并做交叉哈希校验；使用方先按声明身份恢复依赖编辑，再做首次检查和实例化，不重复织入。插件构造的调用和隐藏参数的提供调用与源码调用一样准备被调函数体；依赖契约在展开前按最终 HIR 登记，沿 inline 展开传递，并细分为共享泛型调用（记录逻辑实参集）、本地特化以及内嵌体与实际消费的 `const val`（见 [B8-2](./adr/batch8/2：泛型依赖粒度、函数体契约与热替换兼容性.md)）；缺少内联模板时报告内部错误。可复用体的指纹包含声明处绑定及 inline 被调的函数体，不含形参默认值。实际省略的默认值按被调模板和声明中的参数槽单独导入，覆盖普通、inline、泛型函数、泛型类型成员及接口方法。接口分派和插入隐藏参数只调整调用时的槽号，保留声明槽号。泛型接口的默认值按逻辑类型实参绑定。ABI 与函数体指纹分别反映最终实现签名和展开前模板，见 [B7-5](./adr/batch7/5：插件变换后的模块契约与函数体指纹.md)。

[测试发现插件](../cli/discovery.cpp) 使用同一接口生成注册表。插件 ABI 7 可沿所有者句柄逐级查找外层声明，声明节点提供所属模块与命名空间。注解另提供注解声明的模块与命名空间，发现插件据此识别框架声明。测试项目显式依赖 [test 模块](../test/yaniko.module.yaml)。同一模式中的测试共用空间，各自调用宿主入口，单项 panic 后继续。两种模式各有独立空间。

## 部署形态

| 形态 | 链接的组件 | 用途 |
| --- | --- | --- |
| `yani.exe` | ykc + ykdev + ykrt-core + ykrt-vm | 开发者日常运行、构建、打包 `.yklib`、测试、监听热更新 |
| `yani-host.exe` | ykrt-core + ykrt-vm | 按拓扑序装载 `.ykb` / `.ykn` / `.yklib`（自动预装同目录 SDK 的 `std`）后作测试程序或小工具 |
| 嵌入宿主·纯 AOT 发布版 | ykrt-core + `.ykn` / `.yklib` 模块映像 | 最轻的发布形态；映像放在应用目录，或嵌入宿主 exe 资源从字节装载 |
| 嵌入宿主·插件脚本 | ykrt-core + ykrt-vm（插件以源码交付时再加 ykc） | 宿主把 YaniKode 当插件脚本加载 |
| 嵌入宿主·开发版 | ykrt-core + ykrt-vm + ykc + ykdev | 宿主内热更新 |
| `ykrt.dll` / `ykc.dll` | 同上组件的动态库形态 | 给 C#、Rust 等非 C++ 宿主或 LSP 等工具使用 |

不支持系统级安装共享运行时；ykrt 体积小，随应用自带。

## 系统级硬约束

1. **平台与构建基线**：仅支持 Windows（x64、ARM64）。编译器、ykdev 用 C++20，运行时用 C11，仓库通过 `xmake`（默认 `clang-cl` 工具链）构建；用户侧 AOT 后端调用外部 Clang + `lld-link`（`x86_64-pc-windows-msvc` / `aarch64-pc-windows-msvc`，零 Windows SDK 与 `libcmt.lib` 依赖，见 [B6-1](./adr/batch6/1：构建系统与AOT工具链转轨xmake与Clang-LLD.md)）。
2. **对外纯 C ABI**：`include/yaniko/` 下的 `.h` 头文件（`runtime.h`、`bind.h`、`compiler.h`、`plugin.h`、`dev.h`、`aot.h`）只暴露 C11 类型与函数；任何 C++ 异常不得穿越该边界（`bind.hpp` 为叠加于 `runtime.h` 之上的仅头文件 C++20 便利封装）。
3. **一份运行时代码，多个空间**：
   - 一个宿主进程只有一份 ykrt 代码（静态嵌入或 `ykrt.dll` 二选一）。AOT 模块映像 `.ykn` 不含运行时副本，只经装载时传入的运行时函数表调用 ykrt，也不导入任何系统函数（M3 起取代静态 `.lib`，见 [B3-4](./adr/batch3/4：原生模块映像与空间导入表.md)）。从内存字节装载时由 ykrt 自带装载器映射，从文件装载时走系统 `LoadLibrary`（见 [B3-6](./adr/batch3/6：模块装载接口与映像去CRT.md)）。
   - 每个映像在进程内只映射一次，代码只读、所有空间共用；每个空间装载该模块时，各自分配并初始化一份顶层变量、`object` 单例与导入表。AOT 代码一律经显式传入的 `YkSpace*` 访问这些状态，不为它们生成 C 全局变量（映像内唯一的全局状态是进程级的运行时函数表副本），也不读线程局部变量。
   - 映像可在安全点装入正在运行的空间，但不能替换或卸载；所有用到它的空间销毁后才释放。
   - 一个空间同一时刻只能被一个线程使用（宿主亦可选择将空间固定至指定 OS 线程）；不同空间可在不同线程上并行。对象不能跨空间传递，宿主只能在空间之间深拷贝纯值与可拷贝复合值。
4. **core 与 vm / ykc 可分离**：`ykrt-core` 不得引用 `ykrt-vm`、`ykc` 或 `ykdev` 的符号（构建期自动扫描归档未定义符号校验）；vm 通过 core 提供的注册接口挂入（解释器栈根扫描、闭包进入解释器蹦床、字节码装载与安全点热替换钩子等）。
5. **双模 ABI 同一性**：解释器与 AOT 代码共享完全一致的 C 内存布局、Shadow Stack GC 堆与 `YkClosure` 函数闭包头，可在同一空间内互相调用，禁止为任一执行模式单独设计对象内存表示（详见 [B1-1：双模同构与转译C实现AOT](./adr/batch1/1：双模同构与转译C实现AOT.md)）。类型身份只认 `TypeId`：同一类型在不同模块映像中可能各有一份 `YkTypeDesc`，不得比较描述符指针。
6. **跨模块链接与热替换**：跨模块调用一律经调用方模块在该空间中的导入表，由空间在装载时按名字与契约指纹回填；调用点不区分对方是 AOT 还是字节码（AOT 调字节码经导入方生成的同签名转接函数进入 VM 蹦床），因此模块不论形态都可互相依赖（M4 起，见 [B3-4](./adr/batch3/4：原生模块映像与空间导入表.md)）。只有字节码模块支持热替换，且只能在**安全点**执行：目标空间的调用栈上没有任何 YaniKo 帧（通常由宿主在消息循环空闲或帧间调用）。
7. **错误处理与非局部跳转**：语言层不提供 `try/catch`。可恢复错误通过 `Result<T, E>` 或 `T?` 传播；不可恢复错误触发 `panic`。`panic` 的回卷只允许穿越 YaniKo 自身的栈帧（字节码与 AOT 生成的 C 帧），**严禁穿越外部原生帧**（`@Native` / `@External` 调用、Win32 回调）；无法合法回卷时直接终止进程（语义见 [LANG.md](./LANG.md)，取舍见 [B1-6：语言特性与错误处理边界](./adr/batch1/6：语言特性与错误处理边界.md)）。
8. **领域解耦**：`ykc` 与 `ykrt` 严禁硬编码任何特定上层框架（如特定声明式 UI 框架）的专属注解或运行时数据结构；领域级编译增强一律通过 `include/yaniko/plugin.h` 挂载 Typed HIR 插件完成（详见 [B1-5：开放Typed-HIR编译器插件接口](./adr/batch1/5：开放Typed-HIR编译器插件接口.md)）。
9. **CLI 非交互原则**：`yani` 所有子命令必须支持通过命令行参数、`yaniko.module.yaml` 与 `yaniko.local.yaml` 一次性提供完整输入，禁止在缺省参数时阻塞等待终端人工交互输入。

## 热更新分层

| 层 | 位置 | 职责 |
| --- | --- | --- |
| 替换机制 | ykrt-vm | 在安全点批量替换 `.ykb`，保留 GC 堆、已有顶层值和单例身份。整批静态预检通过后、物化新增 `@Native val` 之前切换到一致候选执行视图（模块槽、VM 与 AOT 导入、旧版本转发、存量对象分派与兼容闭包），全部初始化成功才发布；失败时按撤销日志恢复全部路由与旧模块槽，失败候选转为失败退役版本，不恢复共享对象字段与数组元素。退役版本只在仍被对象、闭包、活跃帧或根引用时保留，转发链提交时折叠为一跳 |
| 编排 | ykdev | 后台线程基于不可变快照调用 `ykc` 增量重编译；以与 VM 提交相同的静态判定器对比新旧布局/分派/全局，重验共享泛型实例并联动重编内嵌变更的字节码下游；只有请求序号、活跃代数与空间热替换代数都与当前一致的候选才会在宿主安全点 `yk_dev_poll()` 中提交 |
| 文件监视 | ykdev（可选） | 自带 Win32 重叠目录监视，或接收宿主送入的内存源码与文件变化通知；`yani run --watch` 直接复用 `ykdev` |

具体可替换与拒绝的规则见 [LANG.md](./LANG.md) 的“热替换规则”。

## 模块与依赖契约

模块（Module）是编译、分发与 `internal` 可见性的单位：一个 `yaniko.module.yaml`（严格 YAML 1.2 子集，见 [B5-1](./adr/batch5/1：yani.yaml模块清单与依赖隔离边界.md)、[B6-2](./adr/batch6/2：模块清单拆为几个yaniko.xxx.yaml.md)）对应一个模块，声明模块名、依赖项（默认私有，`api: true` 表示公开透出；私有依赖符号不得出现在本模块 `public` 签名、`public inline` 体、`public` 泛型体及 `@PublishedApi` 声明中）、外部 DLL 搜索目录、编译器插件与目标架构，编译产出单个模块的 `.ykn` 或 `.ykb`，或经 `yani pack` 打包为 `.yklib`（不合并打入依赖模块代码）。本机私有 CLI 环境配置（如 `llvm_dir`）物理隔离在列入 `.gitignore` 的 `yaniko.local.yaml` 中，仅由 `cli` 向上查找读取，`ykc` 与 `compiler.h` 完全不感知。标准库本身是名为 `std` 的独立模块（所有非 `std` 模块默认隐式 `api: true` 依赖 `std`，见 [B5-2](./adr/batch5/2：std独立模块、两层命名空间与Boxed改名.md)）。空间内所有模块地位平等、无主从之分；ykrt 不内置磁盘模块搜索路径，由宿主在安全点按依赖拓扑序（含率先装入 `std`）显式分三阶段装载：① 校验静态依赖与宿主绑定契约 -> ② 物化 `@Native val`（含同模块延迟构造计划） -> ③ 执行普通顶层初始化；阶段 ②/③ 发生可恢复 `panic` 时立即从活跃模块表撤下，失败实例或版本永久保持失败态（逃逸对象与闭包访问其模块状态确定性 `panic`，从不转发到同名新实例），在不再可达后由 GC 物理释放描述符、代码与映像（见 [B4-1](./adr/batch4/1：空间外部能力、描述符魔数与模块装载模型.md)、[B8-4](./adr/batch8/4：@Native顶层值注入与空间分阶段原子装载.md)）。模块内的命名空间（`namespace`）只负责命名，规则见 [LANG.md](./LANG.md)。第三方库支持两种引入形态（详见 [B1-7](./adr/batch1/7：模块契约与yklib依赖分发.md)）：

- **源码依赖**：直接引用含 `yaniko.module.yaml` 的本地目录参与联合编译。
- **预编译契约包（`.yklib`）**：带魔数 `"YKLIB\x01\x07\x21"`、版本信息与载荷校验和（当前仍为格式 `1`）。供编译器消费的部分含公开契约、剥离后的声明与模板 AST、预计算的语义信息和插件变换计划。下游恢复这些输入后仍经类型检查，不依赖上游源码；[B8-10](./adr/batch8/10：预编译包中的符号化TypedHIR.md) 的符号化 Typed HIR 与格式 `2` 尚未落地。外层头之外，包校验、提取、空间直装与编译消费都逐一核对内嵌 `.ykb` 的格式版本与模块名、内嵌 `.ykn` 的 `.ykmeta` ABI、模块名与机器类型，打包端拒绝混装。运行时可直接提取包内的 `.ykb` 或目标架构的 `.ykn`。

`.ykb` 文件头带魔数 `0D 00 07 21` 与主/次格式版本号（当前 `2.1`）。版本检查拒绝不同主版本及更高次版本，冷装载与热替换都在读取版本相关内容前拒绝 `1.x`（见 [B8-11](./adr/batch8/11：强契约产物的版本迁移.md)）。`ykrt-vm` 检查节边界、值类型图是否有环、操作码与寄存器窗口，这不是安全沙箱。

`.ykn` 使用标准 PE 头，带 `.ykmeta` 映像元数据节（运行时 ABI 与模块名，无需执行映像即可核对），`YkModuleDesc` 以魔数 `0x0D000721` 开头。映像只读共享，每次装载创建独立实例。装载时先核对 `.ykmeta`，再校验描述符魔数、运行时 ABI、宿主契约与导入指纹，不匹配则在初始化前拒绝（见 [B3-4](./adr/batch3/4：原生模块映像与空间导入表.md)、[B4-1](./adr/batch4/1：空间外部能力、描述符魔数与模块装载模型.md)、[B8-3](./adr/batch8/3：宿主类型绑定、构造契约与C-C++双层SDK.md)）。

## 原生互操作

宿主主动调用脚本顶层函数与脚本调用 `@Native` 是两个方向。前者只能选择 `public` 导出，按模块、函数名与参数类型列表唯一匹配后核对返回类型，可解析为 `YkFuncHandle` 复用（`host_call.c`）；后者在装载时校验声明签名。闭包携带规范化函数类型签名，`yk_closure_call` 跨界调用前核对（见 [B8-7](./adr/batch8/7：宿主导出调用与闭包签名契约.md)）。

YaniKo 与原生代码有两条通道，取舍见 [B1-8：原生互操作分层](./adr/batch1/8：原生互操作分层.md)、[B4-2：@External直接互操作与原生回调后置](./adr/batch4/2：@External直接互操作与原生回调后置.md)、[B6-4：双层FFI模型与std.ffi作用域内存固定](./adr/batch6/4：双层FFI模型与std.ffi作用域内存固定.md) 与 [batch8](./adr/batch8/)：

- **`@Native`（宿主绑定能力与顶层值注入）**：宿主经纯 C11（`runtime.h` + `bind.h`）或 C++20（`bind.hpp`）为空间声明公开类型契约、注册带签名契约的原生函数（统一参数帧调用约定 `void fn(YkSpace*, void* args, void* ret)`；`yk_space_bind_native_ex` 另带引用计数管理的宿主载荷，`bind.hpp` 的运行期函数指针绑定即基于它，C++ 动态类型映射存放在空间级宿主上下文槽）并一次性注入顶层 `@Native val`（支持同模块类型的延迟构造计划），装载期在顶层初始化前完成双向契约硬校验；`class` 实例统一经编译器导出的合法构造与公开属性/方法入口访问（严禁裸按偏移写 GC 对象）；原生资源走 `std.NativeHandle` 唯一释放权与 Finalizer，纯值 `Array<T>` 支持借用期零拷贝访问，宿主 C/C++ 函数可包装为带可追踪捕获与清扫后延迟清理的 `YkClosure`。
- **`@External`（直接调用 C/Win32 DLL 导出与原生回调）**：AOT 经模块的外部函数槽调用，目标由 `ykrt-core` 装载模块时优先按空间登记的外部 DLL 搜索目录（`LoadLibraryExW`）及系统默认路径（`LoadLibraryW`）解析并用 `GetProcAddress` 填入（映像本身不导入系统 DLL）；解释器由 `ykrt-vm` 用纯 C 的固定形状函数指针调用实现；原生回调由 `ykrt-core` 双模共用的 512 槽只读静态短桩池 + x64/ARM64 汇编统一入口（零动态可执行代码、保持 ACG 兼容）配合 `std.ffi.NativeCallback<F>` 单向无环所有权句柄（非拥有槽关联 + GC 清扫孤儿槽注销 + 默认绑定注册线程）实现（见 [B8-6](./adr/batch8/6：双模原生回调、非拥有槽生命周期与线程边界.md)）。

**能力按空间划分**：宿主（含作为官方宿主壳的 `yani.exe` 与 `yani-host.exe`，统一经公开 `runtime.h` 配置，不设双轨）为每个空间注册 `@Native` 函数、配置外部 DLL 搜索目录并决定是否开启 `@External`。新建空间**默认禁用 `@External`**（禁用时，含 `@External` 的模块拒绝装载并返回 `YK_ERR_DENIED`，且运行期调用 `std.ffi` 裸地址辅助原语会直接 `panic`）；`yani.exe` / `yani-host.exe` 显式开启，嵌入宿主可让插件空间保持默认关闭而只用 `@Native`。YaniKo 不提供安全沙箱，加载的代码须为受信任代码。

## 注解的两类

- **编译器内置属性**：`@Native`、`@External`、`@Pointer`、`@MutablePointer`、`@WideString`、`@CString`、`@Align`、`@DslMarker`、`@PublishedApi` 等，由 `ykc` 前端直接识别，不经过插件。
- **用户自定义注解**：`annotation class` 声明，完整保留到 Typed HIR，供插件读取和改写。
