#ifndef AGNI_SRC_BACKEND_X64_REGISTERS_H_
#define AGNI_SRC_BACKEND_X64_REGISTERS_H_

#include <cstdint>

namespace crux::x64 {

// Integer, SIMD and condition code fields use the x86-64 encoding.

enum Reg : uint8_t {
    kRax = 0,
    kRcx = 1,
    kRdx = 2,
    kRbx = 3,
    kRsp = 4,
    kRbp = 5,
    kRsi = 6,
    kRdi = 7,
    kR8 = 8,
    kR9 = 9,
    kR10 = 10,
    kR11 = 11,
    kR12 = 12,
    kR13 = 13,
    kR14 = 14,
    kR15 = 15,
};

enum Xmm : uint8_t {
    kXmm0 = 0,
    kXmm1 = 1,
    kXmm2 = 2,
    kXmm3 = 3,
    kXmm4 = 4,
    kXmm5 = 5,
    kXmm6 = 6,
    kXmm7 = 7,
};

enum Cc : uint8_t {
    kCcO = 0x0,
    kCcNo = 0x1,
    kCcB = 0x2,  // CF=1 (ult)
    kCcAe = 0x3, // CF=0 (uge)
    kCcE = 0x4,  // ZF=1 (eq)
    kCcNe = 0x5, // ZF=0 (ne)
    kCcBe = 0x6, // CF=1 || ZF=1 (ule)
    kCcA = 0x7,  // CF=0 && ZF=0 (ugt)
    kCcS = 0x8,
    kCcNs = 0x9,
    kCcP = 0xA,  // PF=1 (parity / NaN)
    kCcNp = 0xB, // PF=0
    kCcL = 0xC,  // SF!=OF (slt)
    kCcGe = 0xD, // SF==OF (sge)
    kCcLe = 0xE, // ZF=1 || SF!=OF (sle)
    kCcG = 0xF,  // ZF=0 && SF==OF (sgt)
};

}  // namespace crux::x64

#endif  // AGNI_SRC_BACKEND_X64_REGISTERS_H_
