# 002 YkFrame统一调用栈与ShadowStack合一

日期 2026-12-09。

## 背景

`panic` 需要在不依赖运行期 PDB / `DbgHelp`、且兼顾 Release 优化与 ARM64 的前提下，打印 `.yk` 源码级调用栈，并在后续支持解释器与 AOT 帧混跑时给出完整交错栈；同时 AOT 函数还需维护精确 GC 的 Shadow Stack。

## 决定

1. **统一帧头 `YkFrame`**：Shadow Stack 与源码行号栈共用同一条线程局部链表，结构为 `{ prev, const YkFuncInfo* fn, int32_t line, uint32_t nroots, void** roots }`，其中 `YkFuncInfo` 为静态函数名与源码路径。
2. **双模共同挂链**：AOT 函数在入口压栈、返回前弹栈，并在函数调用及可能触发 `panic` 的位置前更新 `frame.line`；解释器每次调用同样在 `YkSpace` 上挂入 `YkFrame` 并随 PC 查表更新行号。
3. **与回卷水位绑定**：每次宿主入口记录 `frame_watermark`，`panic` 回卷时直接把 `top_frame` 恢复到入口水位。

## 为什么不选别的

- **不选 `CaptureStackBackTrace` + `DbgHelp` 读 `#line` PDB**：强依赖外部 PDB 文件与系统符号库，Release 内联易丢帧，也无法与解释器帧天然交错。
- **不为调试行号与 GC Shadow Stack 维护两条独立链表**：两条链表会让每个含堆引用的函数多一次压栈/弹栈指针写入，合并后每次调用仅维护单一节点。

## 代价

- AOT 函数每次调用与除零等可 `panic` 点前多一条整型行号赋值指令（即使在 Release 下也保留，以换取确定性源码调用栈）。
