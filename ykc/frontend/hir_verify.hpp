#pragma once
#include "frontend/hir.hpp"
#include <span>

namespace yk {
class HirBuilder {
public:
    explicit HirBuilder(const TypeTable& types) : m_types(types) {}
    std::unique_ptr<HirExpr> integer(TypeId type, uint64_t bits, SourceLoc loc) const;
    bool replace(std::unique_ptr<HirExpr>& slot, std::unique_ptr<HirExpr> value) const;

private:
    const TypeTable& m_types;
};

struct HirChanges {
    std::span<const uint32_t> bodies;
    bool declarationsChanged = true;
};
bool verifyHir(const HirModule& mod, DiagnosticEngine& diag, HirChanges changes = {}, bool expanded = true);
} // namespace yk
