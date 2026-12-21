#pragma once

#include <cstdint>

namespace Agni::X64
{

// Integer, SIMD and condition code fields use the x86-64 encoding.

enum class Reg : uint8_t
{
    Rax = 0,
    Rcx = 1,
    Rdx = 2,
    Rbx = 3,
    Rsp = 4,
    Rbp = 5,
    Rsi = 6,
    Rdi = 7,
    R8 = 8,
    R9 = 9,
    R10 = 10,
    R11 = 11,
    R12 = 12,
    R13 = 13,
    R14 = 14,
    R15 = 15,
};

enum class Xmm : uint8_t
{
    Xmm0 = 0,
    Xmm1 = 1,
    Xmm2 = 2,
    Xmm3 = 3,
    Xmm4 = 4,
    Xmm5 = 5,
    Xmm6 = 6,
    Xmm7 = 7,
};

enum class Cc : uint8_t
{
    CcO = 0x0,
    CcNo = 0x1,
    CcB = 0x2,  // CF=1 (ult)
    CcAe = 0x3, // CF=0 (uge)
    CcE = 0x4,  // ZF=1 (eq)
    CcNe = 0x5, // ZF=0 (ne)
    CcBe = 0x6, // CF=1 || ZF=1 (ule)
    CcA = 0x7,  // CF=0 && ZF=0 (ugt)
    CcS = 0x8,
    CcNs = 0x9,
    CcP = 0xA,  // PF=1 (parity / NaN)
    CcNp = 0xB, // PF=0
    CcL = 0xC,  // SF!=OF (slt)
    CcGe = 0xD, // SF==OF (sge)
    CcLe = 0xE, // ZF=1 || SF!=OF (sle)
    CcG = 0xF,  // ZF=0 && SF==OF (sgt)
};

[[nodiscard]]
constexpr auto RegNum(Reg reg) noexcept -> uint8_t
{
    return static_cast<uint8_t>(reg);
}

[[nodiscard]]
constexpr auto XmmNum(Xmm reg) noexcept -> uint8_t
{
    return static_cast<uint8_t>(reg);
}

[[nodiscard]]
constexpr auto CcNum(Cc cc) noexcept -> uint8_t
{
    return static_cast<uint8_t>(cc);
}

} // namespace Agni::X64
