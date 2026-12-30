#include "ir/OperandText.hpp"

#include <cstdio>
#include <string>

#include "model/WideConstant.hpp"
#include "model/WideDecimal.hpp"

auto main() -> int
{
    const unsigned _BitInt(256) k_Bit = 1;
    const Agni::Wide k_Minimum = -static_cast<Agni::Wide>(k_Bit << 127U);
    const Agni::Wide k_Maximum = static_cast<Agni::Wide>((k_Bit << 128U) - 1);
    if (Agni::WideDecimal(k_Minimum) != "-170141183460469231731687303715884105728" ||
        Agni::WideDecimal(k_Maximum) != "340282366920938463463374607431768211455" || Agni::WideDecimal(0) != "0")
    {
        std::fprintf(stderr, "integer literal spelling changed\n");
        return 1;
    }
    if (Agni::Lowering::SlotName(17) != "%s17" || Agni::Lowering::SlotName(0) != "%s0")
    {
        std::fprintf(stderr, "SSA slot spelling changed\n");
        return 1;
    }
    return 0;
}
