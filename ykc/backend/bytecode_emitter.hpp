#pragma once

#include "common/diagnostic.hpp"
#include "lowering/lir.hpp"

#include <cstdint>
#include <vector>

namespace yk {

std::vector<uint8_t> emitBytecode(const LirModule& mod, DiagnosticEngine& diag);

} // namespace yk
