#include "ir/OperandText.hpp"

#include <cstdio>
#include <exception>
#include <stdexcept>
#include <string>

#include "model/WideConstant.hpp"
#include "model/WideDecimal.hpp"

auto main() -> int
try
{
    const Agni::Wide k_Bit = 1;
    const auto k_Minimum = -(k_Bit << 127);
    const auto k_Maximum = (k_Bit << 128) - 1;
    if (Agni::WideDecimal(k_Minimum) != "-170141183460469231731687303715884105728" ||
        Agni::WideDecimal(k_Maximum) != "340282366920938463463374607431768211455" || Agni::WideDecimal(0) != "0")
    {
        throw std::runtime_error("integer literal spelling changed");
    }
    if (Agni::Lowering::SlotName(17) != "%s17" || Agni::Lowering::SlotName(0) != "%s0")
    {
        throw std::runtime_error("SSA slot spelling changed");
    }
    return 0;
}
catch (const std::exception& e)
{
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
