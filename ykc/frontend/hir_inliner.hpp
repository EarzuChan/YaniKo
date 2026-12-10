#pragma once

#include "common/diagnostic.hpp"
#include "frontend/hir.hpp"

namespace yk {

// 在 Typed HIR 层执行 inline 函数与内联 Lambda 展开（含直接/间接递归检测）
void inlineHirModule(HirModule& mod, DiagnosticEngine& diag);

} // namespace yk
