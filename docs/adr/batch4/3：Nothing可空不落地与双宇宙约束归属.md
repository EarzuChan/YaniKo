# 003 Nothing?不落地与双宇宙约束归属

日期 2026-12-10。

## 背景

YaniKo 将类型分为引用宇宙（顶类型 `AnyRef`，8 字节 GC 指针）与值宇宙（约束 `AnyValue`，连续内存平铺），二者无公共父类型。`Nothing` 作为永不返回的底类型可横跨两个宇宙；但无期望类型时 `null` 字面量的类型为 `Nothing?`，它同时是引用可空（如 `String?`）与值可空（如 `Int?`）的子类型。若允许 `val x = null` 或 `arrayListOf(null)` 将 `Nothing?` 推导为变量或泛型实参，就必须回答它归属哪个宇宙、物理占几字节，以及是否满足 `AnyRef` / `AnyValue` 约束。

## 决定

1. **`Nothing?` 不得落地为实际存储类型或泛型实参**：`Nothing?` 仅作为推导期类型存在，用于在有期望类型时匹配任意 `T?`。无期望类型的 `val x = null`、`arrayListOf(null)`，以及将 `Nothing?` 显式写成变量、字段、参数、返回值或泛型实参，一律编译报错，要求显式写出具体可空类型（如 `val x: String? = null`、`arrayListOf<Int?>(null)`）。
2. **约束归属**：`Nothing` 作为底类型满足任意泛型约束（运行期永不可达）；`Nothing?` 既不归属 `AnyRef` 也不归属 `AnyValue`。
3. **无物理布局**：编译器与运行时不为 `Nothing?` 定义独立内存布局或 `YkTypeDesc`。

## 为什么不选别的

- **把 `Nothing?` 物理归为 8 字节恒空指针并走引用共享**：虽能复用 `ArrayList<AnyRef>`，但 `Nothing?` 同时也是值可空的子类型，硬归到引用宇宙在语义上自相矛盾，还会放过 `val x = null` 这类大概率漏写类型的代码。
- **把 `Nothing?` 当作 0/1 字节值类型特化**：会污染 `AnyValue`（使 `Box(null)` 变成 `Box<Nothing?>`），且为毫无实际用途的类型增加特化分支。

## 代价

- 不能写 `val x = null` 或 `listOf(null)` 这类无类型标注的纯 `null` 定义，需显式标注具体可空类型（日常极少真正需要 `List<Nothing?>`）。
