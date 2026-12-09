#pragma once

#include "lowering/lir.hpp"

#include <cstdint>
#include <vector>

namespace yk {

std::vector<uint8_t> emitBytecode(const LirModule& mod);

} // namespace yk
