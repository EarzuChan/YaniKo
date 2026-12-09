#pragma once

#include "lowering/lir.hpp"

#include <string>

namespace yk {

struct C11EmitOutput {
    std::string cSource;
    std::string moduleSymbol;
};

C11EmitOutput emitC11(const LirModule& mod);

} // namespace yk
