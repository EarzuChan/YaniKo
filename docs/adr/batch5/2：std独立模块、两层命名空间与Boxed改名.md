# 002 std独立模块、两层命名空间与Boxed改名

> 本文已将[批次2的“3：运行时统一格式与值类型写回及Prelude过渡”](../batch2/3：运行时统一格式与值类型写回及Prelude过渡.md)第 4 点中把 `Prelude.yk` 并入每个编译单元的过渡做法废弃；并将[批次1的“10：类型体系与无继承无反射”](../batch1/10：类型体系与无继承无反射.md)第 4 点、[批次3的“5：泛型值类型特化与引用类型共享”](../batch3/5：泛型值类型特化与引用类型共享.md)第 7 点与[批次4的“3：Nothing可空不落地与双宇宙约束归属”](../batch4/3：Nothing可空不落地与双宇宙约束归属.md)中的显式装箱类名 `Box` 更名为 `Boxed`。

日期 2026-12-10。

## 背景

M4 要补齐 `Result<T, E>`、集合族、区间、作用域函数与泛型 `print` / `println` 等完整核心标准库。M1 把 12 行 `Prelude.yk` 嵌入每个编译单元的过渡方案在多模块与泛型共享（[B3-5](../batch3/5：泛型值类型特化与引用类型共享.md)）下会导致各模块的 `ArrayList` 等类型分裂并重复生成代码。同时需敲定标准库模块命名（`std` vs `yani`）、子命名空间与自动导入的划界、无公开 `Array<T>` 前提下的集合底层存储，以及自动导入的装箱类名 `Box` 与声明式 UI 常见布局组件 `Box { ... }` 的重名冲突。

## 决定

1. **`std` 为独立一等模块**：
   - 标准库模块定名为 `std`（随 SDK 预编译产出 `std.ykb` 与 `std_<arch>.ykn`）；所有非 `std` 模块默认隐式 `api: true` 依赖 `std`。
   - `std` 内的非泛型代码及引用泛型规范实例（如 `ArrayList<AnyRef>`、`HashMap<AnyRef, AnyRef>`）仅在 `std` 中生成一份并导出共享；`inline` 函数与值类型泛型实例仍按 [B3-5](../batch3/5：泛型值类型特化与引用类型共享.md) 在调用方模块内展开或特化。
   - `ykrt` 不为 `std` 开特权或内置找盘，宿主创建 `YkSpace` 后按依赖拓扑序率先装入 `std`。
2. **按自动导入划界的两层命名空间**：
   - **根 `namespace std`（自动导入层）**：承载全部默认自动导入的核心符号（`Boxed`、`Result`、`Pair`、`Comparable`、`AutoCloseable`、常用集合 `List`/`ArrayList`/`Set`/`HashSet`/`Map`/`HashMap` 与构造辅助、区间步进、作用域函数、`use`、`lazy`、泛型 `print`/`println`/`panic`）。编译器对每个源文件仅隐式注入一条 `import std.*`（`std/src/` 下物理文件仍可按子目录分类存放）。
   - **子命名空间 `std.<领域>`（显式导入层）**：非全局自动导入的扩展功能（如 `std.math`、未来的 `std.io` 或低频专用容器）置于子命名空间，使用时显式 `import`。
3. **`std` 内部连续数组原语**：在 `std` 模块内提供仅 `internal` 可见的动态连续 GC 数组原语承载纯 `.yk` 实现的 `ArrayList`、`HashMap`、`HashSet`，不向用户开放 `Array<T>`，保证 `ArrayList<Vec2>` 等值类型容器零装箱连续平铺且支持精确 GC 扫描元素内嵌套引用。
4. **显式装箱类更名为 `Boxed<T : AnyValue>`**：取代原名 `Box`，与 `toAny()` 配套使用（`val a: AnyRef = Boxed(1)`、`a is Boxed<Int>`）。

## 为什么不选别的

- **继续把 `std` 源码并入每个模块编译**：`ArrayList<String>` 等类型在不同模块间 `TypeId` 与代码分裂，违反 [B3-5](../batch3/5：泛型值类型特化与引用类型共享.md) 引用规范实例由定义方模块导出的规则，且显著放大每个模块的产物体积与编译耗时。
- **标准库模块命名为 `yani`**：Debug 构建产出的 `yani.pdb` 会与同目录下 `yani.exe` 的 PDB 文件重名冲突，且不如 `std` 一眼区分“工具链”与“标准库”。
- **把常用集合拆入 `std.collections` 再由编译器暗中自动导入多个子包**：徒增编译器隐式导入白名单复杂度与报错全限定名长度；“根 `std` 即自动导入、子命名空间即显式导入”规则最自洽。
- **保留类名 `Box` 或改名 `Wrapper`**：`Box` 与 Compose 风格 UI DSL 的高频 `Box { ... }` 容器在 `import ui.*` 通配导入下直接撞名；`Wrapper` 在业务代码中过于泛化且无法传达“值类型装箱”语义。

## 代价

- 纯 C/C++ 嵌入宿主初始化 `YkSpace` 时，需先装载一次 `std.ykn`（或 `std.ykb`）再装载业务模块。
- 文档中早先提及的 `Box` 统一迁移为 `Boxed`。
