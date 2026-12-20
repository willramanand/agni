#include "sema/body/IntegerFolding.hpp"

#include <cstddef>
#include <optional>
#include <string_view>

#include "diagnostics/Recovery.hpp"
#include "model/Ast.hpp"
#include "model/Display.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

auto FoldIntegerMethod(const Program& program, Source& source, std::string_view op, Wide v, Wide n, const Type& t,
                       Span span) -> std::optional<Wide>
{
    using Bits = unsigned _BitInt(256);
    const int k_W = t.Bits();
    if (k_W <= 0)
    {
        return std::nullopt; // int_method only admits integer types (bits > 0)
    }
    const Bits k_Mask = (Bits{1} << static_cast<unsigned>(k_W)) - 1;
    const Bits k_X = static_cast<Bits>(v) & k_Mask;
    const auto k_Bit = [&](int i)
    {
        return ((k_X >> static_cast<unsigned>(i)) & Bits{1}) != 0;
    };
    const auto k_SignedBack = [&](Bits r) -> Wide
    {
        r &= k_Mask;
        return t.SignedInt() && ((r >> static_cast<unsigned>(k_W - 1)) & Bits{1}) != 0
                   ? static_cast<Wide>(r) - static_cast<Wide>(Bits{1} << static_cast<unsigned>(k_W))
                   : static_cast<Wide>(r);
    };
    const auto k_Swapped = [&]
    {
        Bits r = 0;
        for (int i = 0; i < k_W / 8; ++i)
        {
            r |= ((k_X >> static_cast<unsigned>(8 * i)) & Bits{0xff}) << static_cast<unsigned>(k_W - 8 - 8 * i);
        }
        return r;
    };
    int ones = 0;
    for (int i = 0; i < k_W; ++i)
    {
        ones += k_Bit(i) ? 1 : 0;
    }
    if (op == "count_ones" || op == "count_zeros")
    {
        return Wide{op == "count_ones" ? ones : k_W - ones};
    }
    if (op == "leading_zeros" || op == "trailing_zeros")
    {
        int zeros = 0;
        while (zeros < k_W && !k_Bit(op == "leading_zeros" ? k_W - 1 - zeros : zeros))
        {
            ++zeros;
        }
        return Wide{zeros};
    }
    if (op == "rotate_left" || op == "rotate_right")
    {
        const int k_K = static_cast<int>(static_cast<Bits>(n) % static_cast<Bits>(k_W));
        const int k_Left = op == "rotate_left" ? k_K : (k_W - k_K) % k_W;
        return k_SignedBack(
            k_Left == 0 ? k_X : (k_X << static_cast<unsigned>(k_Left)) | (k_X >> static_cast<unsigned>(k_W - k_Left)));
    }
    if (op == "swap_bytes" || op == "to_be" || op == "from_be")
    {
        return k_SignedBack(k_Swapped());
    }
    if (op == "to_le" || op == "from_le")
    {
        return v; // little-endian targets only (history.md#simd Lane semantics)
    }
    if (op == "reverse_bits")
    {
        Bits r = 0;
        for (int i = 0; i < k_W; ++i)
        {
            r |= static_cast<Bits>(k_Bit(i) ? 1 : 0) << static_cast<unsigned>(k_W - 1 - i);
        }
        return k_SignedBack(r);
    }
    if (op == "is_power_of_two")
    {
        return Wide{ones == 1 ? 1 : 0};
    }
    if (op == "next_power_of_two")
    {
        Bits p = 1;
        while (p < k_X)
        {
            p <<= 1U;
        }
        if (p > k_Mask)
        {
            RecordThreadStop(
                source, "E0501",
                "invalid constant arithmetic: next_power_of_two overflows " + DisplayDiagnosticType(program, t), span);
            return std::nullopt;
        }
        return static_cast<Wide>(p);
    }
    return std::nullopt;
}

auto FoldIntegerBytes(std::string_view op, const Expr& bytes, const Type& t) -> std::optional<Wide>
{
    using Bits = unsigned _BitInt(256);
    const int k_W = t.Bits();
    if (k_W <= 0 || bytes.m_Args.size() != static_cast<size_t>(k_W / 8))
    {
        return std::nullopt;
    }
    Bits r = 0;
    const bool k_Big = op == "from_be_bytes";
    for (size_t i = 0; i < bytes.m_Args.size(); ++i)
    {
        const auto& b = bytes.m_Args[k_Big ? bytes.m_Args.size() - 1 - i : i];
        if (!b || !b->m_Constant)
        {
            return std::nullopt;
        }
        r |= (static_cast<Bits>(*b->m_Constant) & Bits{0xff}) << (8U * i);
    }
    return t.SignedInt() && ((r >> static_cast<unsigned>(k_W - 1)) & Bits{1}) != 0
               ? static_cast<Wide>(r) - static_cast<Wide>(Bits{1} << static_cast<unsigned>(k_W))
               : static_cast<Wide>(r);
}

} // namespace Agni
