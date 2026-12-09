# 001 M2对象模型与GC宿主边界

日期 2026-12-09。

## 背景

M2 引入引用类型、单例与真正的回收器，开工前有 4 处 LANG.md 与既有 ADR 未写明：Finalizer 的挂载范围与公开形态、`class` 自定义 `equals` 的签名与默认 `toString` 的格式、`object` 初始化失败与循环初始化的语义、尾随 Lambda 的里程碑归属。

## 决定

1. **Finalizer 只挂在原生包装对象上**：回收器本期实现 Finalizer 机制（[B1-2](../batch1/2：值类型与ShadowStack精确GC.md) 第 7 条），清扫前调用，内部禁止分配或访问其他 GC 对象；只有“原生包装对象”这一种不透明对象可以挂，任何 `AnyRef` 都不行。创建接口本期只放在 `aot.h` / 内部头供测试使用；`runtime.h` 本期只新增显式回收、堆统计与压力模式开关。原生包装对象的公开构建形态并入 ROADMAP“宿主对象的构建与转换”专题，在 M6 定稿 `runtime.h` 前设计。
2. **`equals` 强类型，默认 `toString` 用身份哈希**：`class` 与 `struct` 一样以 `fun equals(other: Foo): Boolean` 自定义相等，不写 `override`。`==` 静态解析；静态类型为 `AnyRef` / 接口时经 `YkTypeDesc` 动态分派，运行期类型不同直接为 `false`。默认 `toString` 为 `类名@身份哈希的小写十六进制`；身份哈希按空间确定性生成、对象存活期内不变，不取对象地址。
3. **`object` 初始化失败即永久失败**：`object` / `companion` 初始化中 `panic` 后，该单例在该空间内标记为失败，之后每次访问都 `panic`；初始化期间再次访问自身（直接或间接）时 `panic`（循环初始化）。单例状态分三态：未初始化、初始化中、已完成 / 已失败。
4. **尾随 Lambda 归 M2**：与函数类型、`it`、Lambda 参数解构一并在 M2 实现；带接收器的函数类型仍在 M4。

## 为什么不选别的

- **允许任意 `AnyRef` 挂 Finalizer**：等同 JVM 的 `finalize`，会引入对象复活、回收时序依赖与 Finalizer 内访问已回收对象等问题；资源释放应由 `defer` / `use` 与宿主生命周期确定性完成。
- **现在就把原生包装对象 API 放进 `runtime.h`**：宿主对象的构建与转换尚未专题设计，提前公开会在 M6 定稿时形成负担。
- **`override fun equals(other: AnyRef?)`**：YaniKo 没有可重写的 `Any`，且 `struct` 已采用强类型写法；统一为强类型能静态检查参数类型，动态场景由运行期分派补足。
- **默认 `toString` 输出地址**：地址不确定，双模一致性用例无法比对输出，也会泄露内存布局。
- **初始化失败后允许重试**：重试会看到上次初始化的半成品副作用（如已修改的顶层变量），行为难以推理；与 Kotlin/JVM（`ExceptionInInitializerError` 后持续 `NoClassDefFoundError`）一致更可预期。
- **循环初始化返回半初始化对象**：JVM 的做法，会读到未初始化字段，与空安全矛盾。

## 代价

- 宿主在 M6 前无法用公开 API 创建带 Finalizer 的原生包装对象。
- 从 Kotlin 迁来的 `override fun equals(other: Any?)` 需要改写。
- 每个 `object` 访问点多一次三态检查；身份哈希需要在对象内或旁路存储。
