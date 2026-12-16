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
| `ykrt/core/` | 运行时核心（C11）：空间（`space.c`）、`.ykn` 双路径模块映像装载与零 CRT 支持对象（`pe_loader.c`、`image_support.c`）、非移动标记-清除 GC 与 `YkString` / `YkClosure` / `YkTypeDesc` 动态分派及空间级单例槽（`gc_string.c`、`space.c`）、Dragon4 统一数值格式化（`format.c`）、`@Native` 按空间表、`@External` 空间开关与 DLL 解析（M4 起加按空间导入表绑定）、外部帧计数、`panic` 源码栈回卷、原生栈安全余量探测与 `panic_hook`。纯 AOT 宿主只需要它 | `runtime.h`、`aot.h`（供生成 C11/VM 使用）、`bind.hpp`（C++ 便利绑定） |
| `ykrt/vm/` | 字节码层（C11）：`.ykb` 加载与校验（`ykb_loader.c`）、非移动块帧栈非递归寄存器解释器、VM 根扫描回调、闭包进入蹦床与 `@External` 解释器固定形状调用桩（`vm.c`）；后续 M6 扩展字节码热替换机制。通过 `yk_vm_install` 向 core 注册，不链接时 core 照常工作 | `runtime.h`（同一头文件，`yk_vm_install` 可选） |
| `ykc/` | 编译器（C++20）：基础类型布局与 `yaniko.module.yaml` 清单解析（`common/`）、多文件词法/语法/Typed HIR 检查、内联展开、双宇宙泛型实例化（值类型特化、引用类型共享，见 [B3-5](./adr/batch3/5：泛型值类型特化与引用类型共享.md)）与跨模块契约指纹（`frontend/`）、共用 CFG LIR 降级（`lowering/`）、符号编码 + `.ykb` + C11 生成（`backend/`）；Typed HIR 插件宿主 | `compiler.h`、`plugin.h` |
| `ykdev/`（M6） | 开发期热更新编排（C++20）：可选的文件监视、后台调用 ykc 重编译、判定能否热替换、诊断报告，并在安全点调用 ykrt 完成替换 | `dev.h`（M6） |
| `std/` | 标准库模块 `std`（`.yk` 源码）：M1~M3 为内置合并的过渡 `std/prelude/Prelude.yk`；M4 起为独立一等模块（随 SDK 产出 `std.ykb` 与 `std_<arch>.ykn`，根 `namespace std` 自动导入、`std.<领域>` 显式导入，见 [B5-2](./adr/batch5/2：std独立模块、两层命名空间与Boxed改名.md)） | — |
| `cli/` | `yani.exe`（`main.cpp` + `local_config.cpp` + `llvm_toolchain.cpp`，含 `ykc` + `ykrt_vm` + `ykrt_core`；`run` / `build` / `test`、`yaniko.local.yaml` 读取、四级 Clang/LLD 探测与零 CRT `.ykn` 链接）与 `yani-host.exe`（`host_main.c` 最小 `.ykb` / `.ykn` 宿主壳，经公开 `runtime.h` 装载运行） | — |
| `tests/` | 单元测试（`unit/`）、双模一致性 `.yk` 用例（`cases/`、`runner/`，覆盖 `.ykb` 与文件/字节 `.ykn`）、独立输出目录原生测试 DLL（`ext_dll/`）、纯 AOT 仅链 `ykrt_core` 测试（`pure_aot/`）、C11 头文件检查（`c_header_check.c`、`c_aot_header_check.c`、`c_aot_image_header_check.c`）与宿主多空间/`@Native`/`@External` 权限与搜索目录隔离/`@Align` 堆与闭包对齐/`yk_bind`/`panic`/深递归/AOT↔VM 闭包混跑/PE 安全校验/ACG 测试（`host/`） | — |

所有对外头文件位于 `include/yaniko/`（当前含纯 C11 宿主接口 `runtime.h`、代码生成与 VM 支持头 `aot.h`、`compiler.h`、`plugin.h` 及叠加在 `runtime.h` 之上的 C++20 仅头文件模板 `bind.hpp`）。

构建目标（`xmake.lua`，默认 `clang-cl` 工具链并自动导出 `compile_commands.json`）：`ykrt_core`、`ykrt_vm`、`ykimage_support`、`ykc`、`yani`、`yani_host`、`yk_std_modules`、`c_header_check`、`c_aot_image_header_check`、`yk_ext_test`、`yk_ext_iso_a`、`yk_ext_iso_b`、`yk_plugin_*`、`yk_tests`、`pure_aot_test`、`host_tests`，以及自定义任务 `format-check`、`test-all`。

## 当前编译与运行路径

```mermaid
flowchart LR
    SRC[".yk 源码 / 依赖源码"] --> FE["词法与语法分析"]
    FE --> TC["类型检查、按需实例化与声明合成"]
    TC --> HIR["逻辑 HIR、模板变换与实例归属"]
    HIR --> INLINE["内联展开与全量校验"]
    INLINE --> CONTRACT["模块契约定稿"]
    CONTRACT --> LIR["共用 CFG LIR"]
    LIR --> BC["字节码 (.ykb)"]
    LIR --> C11["生成 C11 源码"]
    C11 --> LLVM["Clang + lld-link\n(Windows-MSVC target)"]
    LLVM --> YKN["模块映像 (.ykn)，每架构一份"]
    YKN -->|"运行时装载（文件 / 字节）"| HOST
    BC -->|"运行时加载"| HOST
    subgraph HOST["宿主进程（一份 ykrt 代码）"]
        S1["空间 A：堆 + 顶层状态 + 模块表 + 导入表"]
        S2["空间 B ..."]
    end
```

## Typed HIR 变换边界

[前端流水线](../ykc/frontend/hir_pipeline.cpp) 由正式编译、测试及基准共用。函数模板关联已检查的函数实例，类型模板关联本模块的类型实例及共享视图。未使用的泛型沿用原有诊断时机。

类型引用由正式类型检查器绑定。嵌套声明按所有者路径登记，外层泛型无须实例化。可复用体保留类型操作的目标、表达式结果和逻辑实参，按声明所在模块、命名空间、所有者及递归实参编码。模板占位符按所属声明中的位置区分。隔离检查只向本次构建传递与类型表无关的绑定结果，插件改写后随整模块检查重建。调用 ABI 和布局继续使用物理类型签名。

未注册插件时跳过插件宿主。[有序 Pass](../ykc/frontend/hir_logical.cpp) 按源码声明访问模板。依赖类型实参的结果保留候选和待定状态，具体实例重新决议。改动后保守重建整个检查上下文。M5pre 的按源码区间替换仅用于旧回归。展开前的模板快照单独校验，普通遍历只沿当前函数体的所有权边，符号引用另查。[函数体指纹](../ykc/frontend/hir_fingerprint.cpp) 使用展开前的符号化表达式和声明级改写，排除位置、实例号与句柄。源码 Token 摘要另存。

公开的非内联泛型函数由定义方隔离试检全共享实例。合法的共享实例由定义方导出，试检失败不改变未使用模板的诊断时机。需要运行时类型或值类型的特化由使用方生成。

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
- **跨模块边界**由定义方提供最终调用契约和已改写的可复用模板。分开编译时，`yk_compile_linked` 按依赖顺序借用定义方编译结果，同时检查源码是否一致。使用方先按声明身份恢复依赖编辑，再做首次检查和实例化，不重复织入。插件构造的调用和隐藏参数的提供调用与源码调用一样准备被调函数体；依赖契约在展开前按最终 HIR 登记，沿 inline 展开传递；缺少内联模板时报告内部错误。可复用体的指纹包含声明处绑定及 inline 被调的函数体，不含形参默认值。实际省略的默认值按被调模板和声明中的参数槽单独导入，覆盖普通、inline、泛型函数、泛型类型成员及接口方法。接口分派和插入隐藏参数只调整调用时的槽号，保留声明槽号。泛型接口的默认值按逻辑类型实参绑定。ABI 与函数体指纹分别反映最终实现签名和展开前模板，见 [B7-5](./adr/batch7/5：插件变换后的模块契约与函数体指纹.md)。

[测试发现插件](../cli/discovery.cpp) 使用同一接口生成注册表。插件 ABI 7 可沿所有者句柄逐级查找外层声明，声明节点提供所属模块与命名空间。注解另提供注解声明的模块与命名空间，发现插件据此识别框架声明。测试项目显式依赖 [test 模块](../test/yaniko.module.yaml)。同一模式中的测试共用空间，各自调用宿主入口，单项 panic 后继续。两种模式各有独立空间。

## 部署形态

| 形态 | 链接的组件 | 用途 |
| --- | --- | --- |
| `yani.exe` | ykc + ykdev + ykrt-core + ykrt-vm | 开发者日常运行、构建、热更新 |
| `yani-host.exe` | ykrt-core + ykrt-vm | 按拓扑序装载 `.ykb` / `.ykn`（M3 起，M4 起支持多模块序列并自动预装同目录 SDK 的 `std`）后作测试程序或小工具 |
| 嵌入宿主·纯 AOT 发布版 | ykrt-core + `.ykn` 模块映像 | 最轻的发布形态；映像放在应用目录，或嵌入宿主 exe 资源从字节装载 |
| 嵌入宿主·插件脚本 | ykrt-core + ykrt-vm（插件以源码交付时再加 ykc） | 宿主把 YaniKode 当插件脚本加载 |
| 嵌入宿主·开发版 | ykrt-core + ykrt-vm + ykc + ykdev | 宿主内热更新 |
| `ykrt.dll` / `ykc.dll` | 同上组件的动态库形态 | 给 C#、Rust 等非 C++ 宿主或 LSP 等工具使用 |

不支持系统级安装共享运行时；ykrt 体积小，随应用自带。

## 系统级硬约束

1. **平台与构建基线**：仅支持 Windows（x64、ARM64）。编译器、ykdev 用 C++20，运行时用 C11，仓库通过 `xmake`（默认 `clang-cl` 工具链）构建；用户侧 AOT 后端调用外部 Clang + `lld-link`（`x86_64-pc-windows-msvc` / `aarch64-pc-windows-msvc`，零 Windows SDK 与 `libcmt.lib` 依赖，见 [B6-1](./adr/batch6/1：构建系统与AOT工具链转轨xmake与Clang-LLD.md)）。
2. **对外纯 C ABI**：`include/yaniko/` 下的头文件只暴露 C11 类型与函数；任何 C++ 异常不得穿越该边界。
3. **一份运行时代码，多个空间**：
   - 一个宿主进程只有一份 ykrt 代码（静态嵌入或 `ykrt.dll` 二选一）。AOT 模块映像 `.ykn` 不含运行时副本，只经装载时传入的运行时函数表调用 ykrt，也不导入任何系统函数（M3 起取代静态 `.lib`，见 [B3-4](./adr/batch3/4：原生模块映像与空间导入表.md)）。从内存字节装载时由 ykrt 自带装载器映射，从文件装载时走系统 `LoadLibrary`（见 [B3-6](./adr/batch3/6：模块装载接口与映像去CRT.md)）。
   - 每个映像在进程内只映射一次，代码只读、所有空间共用；每个空间装载该模块时，各自分配并初始化一份顶层变量、`object` 单例与导入表。AOT 代码一律经显式传入的 `YkSpace*` 访问这些状态，不为它们生成 C 全局变量（映像内唯一的全局状态是进程级的运行时函数表副本），也不读线程局部变量。
   - 映像可在安全点装入正在运行的空间，但不能替换或卸载；所有用到它的空间销毁后才释放。
   - 一个空间同一时刻只能被一个线程使用；不同空间可在不同线程上并行。对象不能跨空间传递，宿主只能在空间之间拷贝值。
4. **core 与 vm 可分离**：ykrt-core 不得直接引用 ykrt-vm 的符号；vm 通过 core 提供的注册接口挂入（解释器栈的根扫描、闭包进入解释器的蹦床等）。
5. **双模 ABI 同一性**：解释器与 AOT 代码共享完全一致的 C 内存布局、Shadow Stack GC 堆与 `YkClosure` 函数闭包头，可在同一空间内互相调用，禁止为任一执行模式单独设计对象内存表示（详见 [B1-1：双模同构与转译C实现AOT](./adr/batch1/1：双模同构与转译C实现AOT.md)）。类型身份只认 `TypeId`：同一类型在不同模块映像中可能各有一份 `YkTypeDesc`，不得比较描述符指针。
6. **跨模块链接与热替换**：跨模块调用一律经调用方模块在该空间中的导入表，由空间在装载时按名字与契约指纹回填；调用点不区分对方是 AOT 还是字节码（AOT 调字节码经导入方生成的同签名转接函数进入 VM 蹦床），因此模块不论形态都可互相依赖（M4 起，见 [B3-4](./adr/batch3/4：原生模块映像与空间导入表.md)）。只有字节码模块支持热替换，且只能在**安全点**执行：目标空间的调用栈上没有任何 YaniKo 帧（通常由宿主在消息循环空闲或帧间调用）。
7. **错误处理与非局部跳转**：语言层不提供 `try/catch`。可恢复错误通过 `Result<T, E>` 或 `T?` 传播；不可恢复错误触发 `panic`。`panic` 的回卷只允许穿越 YaniKo 自身的栈帧（字节码与 AOT 生成的 C 帧），**严禁穿越外部原生帧**（`@Native` / `@External` 调用、Win32 回调）；无法合法回卷时直接终止进程（语义见 [LANG.md](./LANG.md)，取舍见 [B1-6：语言特性与错误处理边界](./adr/batch1/6：语言特性与错误处理边界.md)）。
8. **领域解耦**：`ykc` 与 `ykrt` 严禁硬编码任何特定上层框架（如特定声明式 UI 框架）的专属注解或运行时数据结构；领域级编译增强一律通过 `include/yaniko/plugin.h` 挂载 Typed HIR 插件完成（详见 [B1-5：开放Typed-HIR编译器插件接口](./adr/batch1/5：开放Typed-HIR编译器插件接口.md)）。
9. **CLI 非交互原则**：`yani` 所有子命令必须支持通过命令行参数、`yaniko.module.yaml` 与 `yaniko.local.yaml` 一次性提供完整输入，禁止在缺省参数时阻塞等待终端人工交互输入。

## 热更新分层

| 层 | 位置 | 职责 |
| --- | --- | --- |
| 替换机制 | ykrt-vm | 仅暴露安全点接收新 `.ykb` 内存字节并原子替换字节码模块函数的接口，不内建文件监视或通信协议；已有闭包与经导入表调用它的 AOT 代码自动路由到新实现 |
| 编排 | ykdev | 后台线程调用 ykc 重编译；对比新旧类型信息判定能否热替换；宿主主线程每帧调用 `yk_dev_poll()`，在安全点应用结果 |
| 文件监视 | ykdev（可选） | 自带监视，或接收宿主送入的“文件已变化”通知；`yani run --watch` 直接使用 ykdev |

具体可替换与拒绝的规则见 [LANG.md](./LANG.md) 的“热替换规则”。

## 模块与依赖契约

模块（Module）是编译、分发与 `internal` 可见性的单位：一个 `yaniko.module.yaml`（严格 YAML 1.2 子集，见 [B5-1](./adr/batch5/1：yani.yaml模块清单与依赖隔离边界.md)、[B6-2](./adr/batch6/2：模块清单拆为几个yaniko.xxx.yaml.md)）对应一个模块，声明模块名、依赖项（默认私有，`api: true` 表示公开透出；私有依赖符号不得出现在本模块 `public` 签名、`public inline` 体、`public` 泛型体及 `@PublishedApi` 声明中）、外部 DLL 搜索目录及后续挂载的编译器插件与打包架构，编译产出单个模块的 `.ykn` 或 `.ykb`（不合并打入依赖模块代码）。本机私有 CLI 环境配置（如 `llvm_dir`）物理隔离在列入 `.gitignore` 的 `yaniko.local.yaml` 中，仅由 `cli` 向上查找读取，`ykc` 与 `compiler.h` 完全不感知。标准库本身是名为 `std` 的独立模块（所有非 `std` 模块默认隐式 `api: true` 依赖 `std`，见 [B5-2](./adr/batch5/2：std独立模块、两层命名空间与Boxed改名.md)）。空间内所有模块地位平等、无主从之分；ykrt 不内置磁盘模块搜索路径，由宿主在安全点按依赖拓扑序（含率先装入 `std`）显式装载并立即执行顶层初始化（见 [B4-1](./adr/batch4/1：空间外部能力、描述符魔数与模块装载模型.md)）。模块内的命名空间（`namespace`）只负责命名，规则见 [LANG.md](./LANG.md)。第三方库支持两种引入形态（详见 [B1-7：模块契约与yklib依赖分发](./adr/batch1/7：模块契约与yklib依赖分发.md)）：

- **源码依赖**：直接引用含 `yaniko.module.yaml` 的本地目录参与联合编译。
- **预编译契约包（`.yklib`，M6 目标）**：内含模块契约（导出符号、版本、契约指纹与所需系统 DLL）、供下游实例化泛型与内联的 Typed HIR、非泛型代码与引用类型规范实例的 `.ykb` 字节码，以及每个目标架构一份 `.ykn` 模块映像。

`.ykb` 文件头带魔数 `0D 00 07 21` 与格式版本号：同一大版本内向后兼容，大版本不同拒绝加载。ykrt-vm 加载 `.ykb` 时做结构校验，防止损坏文件导致崩溃（这不是安全沙箱）。`.ykn` 保持标准 PE 头并在 `YkModuleDesc` 首字段携带魔数 `0x0D000721`，装载时校验魔数、ykrt ABI 版本与各导入项的契约指纹，不匹配即拒绝装载（见 [B3-4](./adr/batch3/4：原生模块映像与空间导入表.md)、[B4-1](./adr/batch4/1：空间外部能力、描述符魔数与模块装载模型.md)）。

## 原生互操作

YaniKo 与原生代码有两条通道，取舍见 [B1-8：原生互操作分层](./adr/batch1/8：原生互操作分层.md)、[B4-2：@External直接互操作与原生回调后置](./adr/batch4/2：@External直接互操作与原生回调后置.md) 与 [B6-4：双层FFI模型与std.ffi作用域内存固定](./adr/batch6/4：双层FFI模型与std.ffi作用域内存固定.md)：

- **`@Native`（宿主注册函数）**：宿主通过 `runtime.h` 按名字为空间注册原生函数，统一调用约定为 `void fn(YkSpace*, void* args, void* ret)`，`args` / `ret` 按 YaniKo 声明的签名以 C 布局排列。解释器与 AOT 都不需要平台相关的调用桩。
- **`@External`（直接调用 C/Win32 DLL 导出）**：AOT 经模块的外部函数槽调用，目标由 ykrt-core 装载模块时优先按空间登记的外部 DLL 搜索目录（`LoadLibraryExW`）及系统默认路径（`LoadLibraryW`）解析并用 `GetProcAddress` 填入（映像本身不导入系统 DLL）；解释器由 ykrt-vm 用纯 C 的固定形状函数指针调用实现；原生回调通过 `ykrt-core` 双模共用的空间绑定蹦床槽与显式生命周期句柄实现（M6）。

**能力按空间划分**：宿主（含作为官方宿主壳的 `yani.exe` 与 `yani-host.exe`，统一经公开 `runtime.h` 配置，不设双轨）为每个空间注册 `@Native` 函数、配置外部 DLL 搜索目录并决定是否开启 `@External`。新建空间**默认禁用 `@External`**（禁用时，含 `@External` 的模块拒绝装载并返回 `YK_ERR_DENIED`，且运行期调用 `std.ffi` 裸地址辅助原语会直接 `panic`）；`yani.exe` / `yani-host.exe` 显式开启，嵌入宿主可让插件空间保持默认关闭而只用 `@Native`。YaniKo 不提供安全沙箱，加载的代码须为受信任代码。

## 注解的两类

- **编译器内置属性**：`@Native`、`@External`、`@Pointer`、`@MutablePointer`、`@WideString`、`@CString`、`@Align`、`@DslMarker`、`@PublishedApi` 等，由 `ykc` 前端直接识别，不经过插件。
- **用户自定义注解**：`annotation class` 声明，完整保留到 Typed HIR，供插件读取和改写。
