# 006 模块装载接口、运行时函数表与映像去CRT

> 本文已将[批次2的4：原生函数表空间隔离与外部帧计数回卷](../batch2/4：原生函数表空间隔离与外部帧计数回卷.md)的 `yk_register_module`、`YkModuleDesc::slot_id_out` 全局注册与按模块名装载机制废弃。

日期 2026-12-10。

## 背景

[B3-4](./4：原生模块映像与空间导入表.md) 定了 AOT 产出 `.ykn` 映像、经运行时函数表调用 ykrt、映像不导入任何系统函数，但没有定宿主用什么接口装载、函数表怎么交给映像，以及现有生成代码的 CRT 依赖怎么去掉。装载接口是公开 ABI（取代 `yk_register_module`），须在 M3 开工前定下。实测把生成代码链接成不带 CRT 的映像时，缺 `memcpy`、`memset`、`__chkstk`、`_fltused` 四个符号；生成 C 还直接调用 `fmod` / `fmodf`。下述做法已用原型验证：x64、ARM64 均能链接出零导入映像；x64 上经 `LoadLibrary` 与从字节自装载两条路径，重定位、展开表注册、`longjmp` 穿过映像栈帧以及在启用 CFG 的宿主中调用均正常。

## 决定

1. **装载接口**：`runtime.h` 以两个函数取代 `yk_register_module`、`yk_module_name`、`yk_space_load_bytecode` 与按名字装载的旧 `yk_space_load_module`：
   - `yk_space_load_module(space, data, size, out_module_name, out_name_cap)`：从内存字节装载，按文件头区分 `.ykb` 与 `.ykn`（`.ykn` 由 ykrt 自带装载器映射）；返回后调用方即可释放缓冲区。
   - `yk_space_load_module_file(space, path_utf8, out_module_name, out_name_cap)`：从文件装载，`.ykn` 一律走系统 `LoadLibrary`（调试器、性能分析器与崩溃转储可见符号，启用 ACG 的进程也能用），`.ykb` 读入后同上。两条路径不设开关。
   - 同一映像在进程内只映射一次：字节来源按内容哈希去重，文件来源由系统去重；按用到它的空间计数，最后一个空间销毁时释放。
   - 同一空间内模块名重复或不在安全点调用时拒绝装载。新增 `YK_ERR_DENIED` 表示策略性拒绝（空间不允许 `@Extern`、进程禁止动态代码），与模块损坏的 `YK_ERR_BAD_MODULE` 区分；具体原因经 `yk_space_last_error` 给出。`YkModuleDesc` 移出 `runtime.h`，只留在 `aot.h`。
2. **握手与运行时函数表**：
   - 映像唯一导出 `const YkModuleDesc* yk_get_module_desc(const YkRuntimeApi* api)`。`YkRuntimeApi` 定义在 `aot.h`：开头为 ABI 版本与表大小，其后是 `aot.h` 中全部运行时辅助函数的指针，以及 `memcpy`、`memset`、`fmod`、`fmodf`。
   - 映像核对版本与表大小后，把整张表复制进自身数据段的 `ykc_rt`，生成代码每次调用运行时只多一次读内存再间接调用，开销与系统 DLL 的导入表相同。进程内只有一份 ykrt，这份副本是进程级的，不属于空间状态。
   - 生成 C 照旧书写 `yk_alloc(...)` 等调用，由 `aot.h` 在映像编译模式（`YK_AOT_IMAGE`）下改写为经 `ykc_rt` 调用；ykrt 侧仍是普通 C 函数，VM 与测试照旧直接调用。
   - `yk_get_module_desc`、`ykc_rt`、`memcpy` / `memset` 转发函数与 `_fltused` 放在随 SDK 分发的预编译目标文件 `ykimage_support.obj` 中；生成 C 只多导出一个固定名字的指针指向本模块描述符，仍不含保留标识符。
   - M6 定稿前 ABI 版本须完全一致；M6 起表只在尾部追加，ykrt 按表大小兼容旧映像（与 `.ykb` 同一大版本内向后兼容一致）。映像已被同进程另一份 ykrt 绑定时拒绝装载（只会出现在 `LoadLibrary` 路径）。
3. **去掉 CRT**：
   - `memcpy` / `memset`（含编译器为大结构体复制、清零自动生成的调用）经 `ykimage_support.obj` 转发给函数表中宿主 CRT 的实现。
   - `__chkstk`（局部变量超过一页时的栈探测）从 `libcmt.lib` 静态链入，只会带进自带展开信息、没有其他依赖的 `chkstk.obj`。
   - `fmod` / `fmodf` 及以后标准库用到的 CRT 数学函数一律经函数表调用，VM 与 AOT 调同一份实现，结果逐位一致。
   - 编译用 `/GS- /guard:cf- /Zl`，不开 `/RTC`（调试版 `/Od /Zi`，发布版 `/O2`）；链接用 `/DLL /NOENTRY /NODEFAULTLIB /INCREMENTAL:NO`，输入为模块目标文件、`ykimage_support.obj` 与 `libcmt.lib`，调试版加 `/DEBUG` 产出 PDB。宿主用 `/MD` 还是 `/MT` 与映像无关，`yani build` 去掉 `--crt`。
   - 新增运行时辅助函数一律在 `aot.h` 声明、以函数形式提供；生成 C 不引用 ykrt 的数据符号，不读线程局部变量，不直接调用其他 CRT 函数。
4. **装载器校验**：机器类型须与当前进程一致；不得有导入表、TLS 与装载配置，入口地址须为 0；重定位只接受 64 位绝对地址（x64 与 ARM64 只会产生这一种）；各节按属性设为读+执行、只读或读写，不允许可写又可执行；以 `RtlAddFunctionTable` 注册展开表（x64 与 ARM64 同一接口）并刷新指令缓存，释放时撤销注册。进程启用 ACG 时从字节装载返回 `YK_ERR_DENIED`，宿主可改用文件装载。

## 为什么不选别的

- **两步式接口（先得到进程级映像句柄 `YkImage*` 再装进空间）**：主要好处是共享映射，内部去重已经做到；多出的句柄生命周期要宿主自己管。
- **文件也走自带装载器、调试时再开开关**：多一个开关与一组测试组合；文件走系统装载器天然可调试，ACG 下也能用。发布期要单文件或不想留映像文件，宿主自己读出字节装载即可。
- **静态链入 CRT 的 `memcpy` / `memset`**：依赖 CRT 初始化时设置的 CPU 特性变量（`__isa_available` 等），实测无法单独链入。
- **自己实现 `memcpy` / `memset` / `__chkstk`**：前两个要防编译器把循环识别回 `memcpy` 造成递归，性能也不如 CRT；`__chkstk` 须为 x64 与 ARM64 各写一份汇编。
- **生成代码经 `YkSpace*` 取函数表**：每次运行时调用多一次读内存；进程内只有一份 ykrt，不必按空间取。
- **借 PE 导入表伪装成导入 `ykrt.dll`**：经 `LoadLibrary` 装载时系统会真的去找 `ykrt.dll`，ykrt 静态嵌入宿主时装载失败。

## 代价

- 编译器为大结构体复制、清零生成的调用多一次间接跳转；小结构体照旧内联复制。
- 从文件装载期间文件被占用，不能覆盖。
- 两条装载路径须保持行为一致，相关测试要按文件与字节各跑一遍。
- 映像以 `/GS-`、`/guard:cf-` 编译，没有栈 cookie 与 CFG 保护；YaniKo 代码自带越界检查，影响有限。
- ARM64 的自装载只验证了交叉链接，尚未在实机运行。
