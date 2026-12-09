# 003 运行时统一格式与值类型写回及Prelude过渡

日期 2026-12-09。

## 背景

M1 三期需要让全部基础整数/浮点类型、`Char`、`String`、`struct` / `data struct`、`InlineArray`、`when`、`for`、`defer` 与 `std/prelude` 在解释器与 AOT 双后端下产生逐字节一致的行为，并预留精确 GC 与后续里程碑的无缝衔接。

## 决定

1. **统一浮点与整数格式化放在 `ykrt_core`（Dragon4 最短十进制表示）**：在 `ykrt/core/format.c` 使用栈上固定大小大整数实现 IEEE-754 `float` / `double` 的 Dragon4 最短可还原十进制表示，按 `[1e-3, 1e7)` 区分定点与科学计数、输出 `-0.0`、`NaN`、`Infinity`、`-Infinity`；VM 与 AOT 共同调用 `yk_fmt_*` 与 `yk_f64_to_*` 饱和转换函数，保证双模逐字节一致，零第三方依赖。
2. **AOT 浮点位模式常量传递**：C11 生成用 `memcpy` 位模式辅助 `ykrt_c_bits_to_f32/f64` 构造浮点常量，避免 C 十进制解析舍入偏差及 `-0.0` / `NaN` 触发 MSVC 常量警告。
3. **值类型聚合体双模表示与取出-修改-写回**：
   - VM 为每个函数帧维护按偏移定位的 `agg_stack` 字节区，寄存器仅存相对于 `agg_stack` 的字节偏移 `u64`（对 `realloc` 免疫），`mutating fun` 首参直接传入接收者偏移，其余参数按值拷贝进被调方缓冲区。
   - LIR 将嵌套字段与下标修改统一降级为“左到右一次性求值并越界检查下标 → 链式读出副本 → 修改/`mutating fun` 调用 → 逆序写回”，使嵌套字段、`InlineArray` 元素与顶层 `var` 保持一致语义。
4. **M1 `std/prelude` 过渡与嵌入式合并**：`std/prelude/Prelude.yk` 在构建期由 CMake 嵌入 `ykc` 并隐式并入每个编译单元；三期中 `print` / `println` / `panic` 暂通过仅对 `Prelude.yk` 开放的内部原语调用 `ykrt_core`（`yk_print_str` / `yk_println_str` / `yk_panic_str`），四期落地 `@Native` 后直接替换为 `@Native("yk.*")` 并删除内部原语。

## 为什么不选别的

- **不用 `snprintf("%.17g")` 做浮点转字符串**：`snprintf` 无法满足“最短可还原十进制表示”（如 `0.3` 易输出 `0.29999999999999999`），且无法直接对齐 `[1e-3, 1e7)` 科学计数规则。
- **不在 VM `YkVmValue` 中存指向 `agg_stack` 的裸指针**：递归调用扩展 `agg_stack` 触发 `realloc` 时裸指针会悬垂；保存偏移量则对扩容完全安全。
- **不把 `print` / `println` 的参数隐式转换留在运行时**：由编译器在调用点降级为 `toString()` + `println(String)`，使 `struct` 自定义 `toString` 在四期切换 `@Native` 时无需改动调用点。

## 代价

- VM 执行聚合体读写多一次 `agg_stack + offset` 基址加法。
- Dragon4 栈上 `BigInt`（44 个 `uint32_t` 字）每次浮点格式化占用约 180 字节栈空间。
