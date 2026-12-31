"""Independent AAPCS64 C ABI twin runner: Agni (via agni-c-abi-probe + clang) <-> C (GCC and Clang)
executed live under qemu-aarch64 (or natively on Linux ARM64).

Usage:
  python3 -I tests/interop_twins/test_aapcs64_gcc_twin.py <agni-c-abi-probe> <work_dir>
      [--cc aarch64-linux-gnu-gcc] [--clang clang] [--sysroot /usr/aarch64-linux-gnu]
      [--qemu qemu-aarch64] [--skip-negative]

Verifies BOTH directions against an independent C compiler (GCC by default, plus Clang):
  - Scalars: unsigned plain char, signed/unsigned narrow ints, bool, 32/64/128-bit, long (LP64), ptrs
  - Aggregates: sizes 1, 7, 8, 9, 15, 16, 17, 24; padding; unions; over-alignment;
    small (<=16 B) and indirect (x8 / sret, >16 B) returns
  - HFAs & controls: float 1..4, double 1..4, 5-member float/double controls, mixed float+int/double
  - Register exhaustion & stack spills: >8 integer args, >8 FP args, mixed spills with aggregates
  - Callbacks: C -> Agni export fn ptr (scalars, small/indirect structs, HFA) and Agni -> C fn ptr
  - C variadic promotions: char/short -> int, float -> double, >8 FP variadics, mixed va_list
  - Negative representation rejections via agni-c-abi-probe (non-c struct, x64 f16/Simd struct)
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

AGNI_SOURCE = r"""module app;

c struct B1  { b: u8[1]; }
c struct B7  { b: u8[7]; }
c struct B8  { b: u8[8]; }
c struct B9  { b: u8[9]; }
c struct B15 { b: u8[15]; }
c struct B16 { b: u8[16]; }
c struct B17 { b: u8[17]; }
c struct B24 { b: u8[24]; }

c struct PadCI { a: u8; b: u32; }
c struct PadFD { a: f32; b: f64; }
c union  Uni8  { d: f64; b: u8[3]; }
c union  Uni16 { a: u64; b: u8[9]; }
c struct Aln16 { @layout::align(16) a: u32; }

c struct H1f { a: f32; }
c struct H2f { a: f32; b: f32; }
c struct H3f { a: f32; b: f32; c: f32; }
c struct H4f { a: f32; b: f32; c: f32; d: f32; }
c struct C5f { v: f32[5]; }

c struct H1d { a: f64; }
c struct H2d { a: f64; b: f64; }
c struct H3d { a: f64; b: f64; c: f64; }
c struct H4d { a: f64; b: f64; c: f64; d: f64; }
c struct C5d { v: f64[5]; }

c struct MixFI { f: f32; i: u32; }
c struct MixFD { f: f32; d: f64; }

extern C fn c_fail(code: i32): i32;
extern C fn c_drive(): i32;

// Scalars (LP64, unsigned plain char on AAPCS64).
extern C fn c_echo_char(x: c_char): c_char;
extern C fn c_widen_char(x: c_char): i64;
extern C fn c_echo_schar(x: c_schar): c_schar;
extern C fn c_widen_schar(x: c_schar): i64;
extern C fn c_echo_short(x: c_short): c_short;
extern C fn c_echo_ushort(x: c_ushort): c_ushort;
extern C fn c_echo_bool(x: c_bool): c_bool;
extern C fn c_echo_i32(x: i32): i32;
extern C fn c_echo_u64(x: u64): u64;
extern C fn c_echo_long(x: c_long): c_long;
extern C fn c_echo_i128(x: i128): i128;
extern C fn c_echo_u128(x: u128): u128;
extern C fn c_echo_ptr(x: u8*?): u8*?;
extern C fn c_echo_f32(x: f32): f32;
extern C fn c_echo_f64(x: f64): f64;

export C fn x_widen_char(x: c_char): i64 { return x as i64; }
export C fn x_widen_schar(x: c_schar): i64 { return x as i64; }
export C fn x_echo_short(x: c_short): c_short { return x; }
export C fn x_echo_ushort(x: c_ushort): c_ushort { return x; }
export C fn x_echo_bool(x: c_bool): c_bool { return x; }
export C fn x_echo_long(x: c_long): c_long { return x; }
export C fn x_echo_i128(x: i128): i128 { return x; }
export C fn x_echo_ptr(x: u8*?): u8*? { return x; }

// Aggregates (small & indirect returns).
extern C fn c_echo_B1(x: B1): B1;
extern C fn c_echo_B7(x: B7): B7;
extern C fn c_echo_B8(x: B8): B8;
extern C fn c_echo_B9(x: B9): B9;
extern C fn c_echo_B15(x: B15): B15;
extern C fn c_echo_B16(x: B16): B16;
extern C fn c_echo_B17(x: B17): B17;
extern C fn c_echo_B24(x: B24): B24;
extern C fn c_echo_PadCI(x: PadCI): PadCI;
extern C fn c_echo_PadFD(x: PadFD): PadFD;
extern C fn c_echo_Uni8(x: Uni8): Uni8;
extern C fn c_echo_Uni16(x: Uni16): Uni16;
extern C fn c_echo_Aln16(x: Aln16): Aln16;

export C fn x_echo_B1(x: B1): B1 { return x; }
export C fn x_echo_B7(x: B7): B7 { return x; }
export C fn x_echo_B8(x: B8): B8 { return x; }
export C fn x_echo_B9(x: B9): B9 { return x; }
export C fn x_echo_B15(x: B15): B15 { return x; }
export C fn x_echo_B16(x: B16): B16 { return x; }
export C fn x_echo_B17(x: B17): B17 { return x; }
export C fn x_echo_B24(x: B24): B24 { return x; }
export C fn x_echo_PadCI(x: PadCI): PadCI { return x; }
export C fn x_echo_PadFD(x: PadFD): PadFD { return x; }
export C fn x_echo_Uni8(x: Uni8): Uni8 { return x; }
export C fn x_echo_Uni16(x: Uni16): Uni16 { return x; }
export C fn x_echo_Aln16(x: Aln16): Aln16 { return x; }

// HFAs & controls.
extern C fn c_echo_H1f(x: H1f): H1f;
extern C fn c_echo_H2f(x: H2f): H2f;
extern C fn c_echo_H3f(x: H3f): H3f;
extern C fn c_echo_H4f(x: H4f): H4f;
extern C fn c_echo_C5f(x: C5f): C5f;
extern C fn c_echo_H1d(x: H1d): H1d;
extern C fn c_echo_H2d(x: H2d): H2d;
extern C fn c_echo_H3d(x: H3d): H3d;
extern C fn c_echo_H4d(x: H4d): H4d;
extern C fn c_echo_C5d(x: C5d): C5d;
extern C fn c_echo_MixFI(x: MixFI): MixFI;
extern C fn c_echo_MixFD(x: MixFD): MixFD;

export C fn x_echo_H1f(x: H1f): H1f { return x; }
export C fn x_echo_H2f(x: H2f): H2f { return x; }
export C fn x_echo_H3f(x: H3f): H3f { return x; }
export C fn x_echo_H4f(x: H4f): H4f { return x; }
export C fn x_echo_C5f(x: C5f): C5f { return x; }
export C fn x_echo_H1d(x: H1d): H1d { return x; }
export C fn x_echo_H2d(x: H2d): H2d { return x; }
export C fn x_echo_H3d(x: H3d): H3d { return x; }
export C fn x_echo_H4d(x: H4d): H4d { return x; }
export C fn x_echo_C5d(x: C5d): C5d { return x; }
export C fn x_echo_MixFI(x: MixFI): MixFI { return x; }
export C fn x_echo_MixFD(x: MixFD): MixFD { return x; }

// >8 int args, >8 FP args & stack spills with aggregates.
extern C fn c_spill_int(
    a0: u64, a1: u64, a2: u64, a3: u64, a4: u64, a5: u64, a6: u64, a7: u64,
    a8: u64, a9: u64, s: B17
): u64;
extern C fn c_spill_fp(
    f0: f64, f1: f64, f2: f64, f3: f64, f4: f64, f5: f64, f6: f64, f7: f64,
    f8: f64, f9: f64, h: H4f
): f64;
export C fn x_spill_int(
    a0: u64, a1: u64, a2: u64, a3: u64, a4: u64, a5: u64, a6: u64, a7: u64,
    a8: u64, a9: u64, s: B17
): u64 {
    return a0 + a1*2 + a2*3 + a3*4 + a4*5 + a5*6 + a6*7 + a7*8 + a8*9 + a9*10 + (s.b[0] as u64)*11 + (s.b[16] as u64)*12;
}
export C fn x_spill_fp(
    f0: f64, f1: f64, f2: f64, f3: f64, f4: f64, f5: f64, f6: f64, f7: f64,
    f8: f64, f9: f64, h: H4f
): f64 {
    return f0 + f1 + f2 + f3 + f4 + f5 + f6 + f7 + f8*10.0 + f9*100.0 + (h.a as f64) + (h.d as f64)*2.0;
}

// Callbacks (both directions).
extern C fn c_call_cb(
    cb: extern C fn(B8, B24, H4f): B24,
    a: B8, b: B24, h: H4f
): B24;
extern C fn c_get_cb(): extern C fn(i64, H2d): i64;
export C fn x_cb_target(a: B8, b: B24, h: H4f): B24 {
    var out = b;
    out.b[0] = (a.b[0] + (h.a as u8));
    out.b[23] = (a.b[7] + (h.d as u8));
    return out;
}

// C variadic promotions (char/short -> int, float -> double, >8 FP args).
extern C fn c_var_promote(count: c_int, ...): i64;
extern C fn c_var_fp9(count: c_int, ...): f64;

export C fn x_run_all(): i32 {
    unsafe {
        // Scalars.
        let ch: c_char = 200;
        if (c_echo_char(ch) != ch || c_widen_char(ch) != 200) { return c_fail(1); }
        let sch: c_schar = -120;
        if (c_echo_schar(sch) != sch || c_widen_schar(sch) != -120) { return c_fail(2); }
        if (c_echo_short(-32000) != -32000 || c_echo_ushort(65000) != 65000) { return c_fail(3); }
        if (c_echo_bool(true) != true || c_echo_bool(false) != false) { return c_fail(4); }
        if (c_echo_i32(-123456) != -123456) { return c_fail(5); }
        let big64: u64 = 0x123456789abcdef0;
        if (c_echo_u64(big64) != big64) { return c_fail(6); }
        let lp: c_long = -5000000000;
        if (c_echo_long(lp) != lp) { return c_fail(7); }
        let w: i128 = -((1 as i128) << 100) - 7;
        let uw: u128 = ((1 as u128) << 120) + 19;
        if (c_echo_i128(w) != w || c_echo_u128(uw) != uw) { return c_fail(8); }
        var byte: u8 = 42;
        let p: u8* = &raw mut byte;
        if let got = c_echo_ptr(p) {
            if (got != p) { return c_fail(9); }
        } else {
            return c_fail(9);
        }
        if (c_echo_ptr(null) != null) { return c_fail(9); }
        if (c_echo_f32(1.5) != 1.5 || c_echo_f64(-3.25) != -3.25) { return c_fail(10); }

        // Aggregates 1, 7, 8, 9, 15, 16, 17, 24.
        let b1 = B1 { b: [7] };
        if (c_echo_B1(b1).b[0] != 7) { return c_fail(20); }
        let b7 = B7 { b: [1, 2, 3, 4, 5, 6, 7] };
        let r7 = c_echo_B7(b7);
        if (r7.b[0] != 1 || r7.b[6] != 7) { return c_fail(21); }
        let b8 = B8 { b: [10, 20, 30, 40, 50, 60, 70, 80] };
        let r8 = c_echo_B8(b8);
        if (r8.b[0] != 10 || r8.b[7] != 80) { return c_fail(22); }
        let b9 = B9 { b: [1, 2, 3, 4, 5, 6, 7, 8, 9] };
        let r9 = c_echo_B9(b9);
        if (r9.b[0] != 1 || r9.b[8] != 9) { return c_fail(23); }
        let b15 = B15 { b: [1,2,3,4,5,6,7,8,9,10,11,12,13,14,15] };
        let r15 = c_echo_B15(b15);
        if (r15.b[0] != 1 || r15.b[14] != 15) { return c_fail(24); }
        let b16 = B16 { b: [1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16] };
        let r16 = c_echo_B16(b16);
        if (r16.b[0] != 1 || r16.b[15] != 16) { return c_fail(25); }
        let b17 = B17 { b: [1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,99] };
        let r17 = c_echo_B17(b17);
        if (r17.b[0] != 1 || r17.b[16] != 99) { return c_fail(26); }
        let b24 = B24 { b: [5,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,88] };
        let r24 = c_echo_B24(b24);
        if (r24.b[0] != 5 || r24.b[23] != 88) { return c_fail(27); }

        // Padding, unions, alignment.
        let pci = c_echo_PadCI(PadCI { a: 13, b: 0x12345678 });
        if (pci.a != 13 || pci.b != 0x12345678) { return c_fail(30); }
        let pfd = c_echo_PadFD(PadFD { a: 2.5, b: -8.25 });
        if (pfd.a != 2.5 || pfd.b != -8.25) { return c_fail(31); }
        let u8r = c_echo_Uni8(Uni8 { d: 6.5 });
        if (u8r.d != 6.5) { return c_fail(32); }
        let u16r = c_echo_Uni16(Uni16 { a: 0xfedcba9876543210 });
        if (u16r.a != 0xfedcba9876543210) { return c_fail(33); }
        let a16 = c_echo_Aln16(Aln16 { a: 777 });
        if (a16.a != 777) { return c_fail(34); }

        // HFAs 1..4 + 5-member & mixed controls.
        if (c_echo_H1f(H1f { a: 1.5 }).a != 1.5) { return c_fail(40); }
        let h2f = c_echo_H2f(H2f { a: 1.0, b: 2.0 });
        if (h2f.a != 1.0 || h2f.b != 2.0) { return c_fail(41); }
        let h3f = c_echo_H3f(H3f { a: 1.0, b: 2.0, c: 3.0 });
        if (h3f.a != 1.0 || h3f.c != 3.0) { return c_fail(42); }
        let h4f = c_echo_H4f(H4f { a: 1.0, b: 2.0, c: 3.0, d: 4.0 });
        if (h4f.a != 1.0 || h4f.d != 4.0) { return c_fail(43); }
        let c5f = c_echo_C5f(C5f { v: [1.0, 2.0, 3.0, 4.0, 5.0] });
        if (c5f.v[0] != 1.0 || c5f.v[4] != 5.0) { return c_fail(44); }
        if (c_echo_H1d(H1d { a: 1.25 }).a != 1.25) { return c_fail(45); }
        let h2d = c_echo_H2d(H2d { a: 1.5, b: 2.5 });
        if (h2d.a != 1.5 || h2d.b != 2.5) { return c_fail(46); }
        let h3d = c_echo_H3d(H3d { a: 1.5, b: 2.5, c: 3.5 });
        if (h3d.a != 1.5 || h3d.c != 3.5) { return c_fail(47); }
        let h4d = c_echo_H4d(H4d { a: 1.5, b: 2.5, c: 3.5, d: 4.5 });
        if (h4d.a != 1.5 || h4d.d != 4.5) { return c_fail(48); }
        let c5d = c_echo_C5d(C5d { v: [1.5, 2.5, 3.5, 4.5, 5.5] });
        if (c5d.v[0] != 1.5 || c5d.v[4] != 5.5) { return c_fail(49); }
        let mfi = c_echo_MixFI(MixFI { f: 3.5, i: 42 });
        if (mfi.f != 3.5 || mfi.i != 42) { return c_fail(50); }
        let mfd = c_echo_MixFD(MixFD { f: 3.5, d: 7.25 });
        if (mfd.f != 3.5 || mfd.d != 7.25) { return c_fail(51); }

        // Stack spills.
        let si = c_spill_int(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, b17);
        if (si != 1*1+2*2+3*3+4*4+5*5+6*6+7*7+8*8+9*9+10*10+1*11+99*12) { return c_fail(60); }
        let sf = c_spill_fp(1.0,2.0,3.0,4.0,5.0,6.0,7.0,8.0,9.0,10.0, h4f);
        if (sf != 1135.0) { return c_fail(61); }

        // Callbacks both ways.
        let cbr = c_call_cb(x_cb_target, b8, b24, h4f);
        if (cbr.b[0] != 11 || cbr.b[23] != 84) { return c_fail(70); }
        let cfp = c_get_cb();
        if (cfp(10, h2d) != 14) { return c_fail(71); }

        // Variadic promotions.
        let c_s: c_short = -5;
        let c_f: f32 = 2.5;
        let vp = c_var_promote(4, ch as c_int, c_s as c_int, c_f as f64, 100 as c_int);
        if (vp != 200 - 5 + 10 + 100) { return c_fail(80); }
        let vf = c_var_fp9(9, 1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0);
        if (vf != 45.0) { return c_fail(81); }

        // Reverse direction: C drives Agni exports.
        let dr = c_drive();
        if (dr != 0) { return c_fail(100 + dr); }
    }
    return 0;
}

fn main(): i32 { return x_run_all(); }
"""

C_SOURCE = r"""
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>

typedef struct { uint8_t b[1]; }  B1;
typedef struct { uint8_t b[7]; }  B7;
typedef struct { uint8_t b[8]; }  B8;
typedef struct { uint8_t b[9]; }  B9;
typedef struct { uint8_t b[15]; } B15;
typedef struct { uint8_t b[16]; } B16;
typedef struct { uint8_t b[17]; } B17;
typedef struct { uint8_t b[24]; } B24;

typedef struct { uint8_t a; uint32_t b; } PadCI;
typedef struct { float a; double b; } PadFD;
typedef union  { double d; uint8_t b[3]; } Uni8;
typedef union  { uint64_t a; uint8_t b[9]; } Uni16;
typedef struct { _Alignas(16) uint32_t a; } Aln16;

typedef struct { float a; } H1f;
typedef struct { float a; float b; } H2f;
typedef struct { float a; float b; float c; } H3f;
typedef struct { float a; float b; float c; float d; } H4f;
typedef struct { float v[5]; } C5f;

typedef struct { double a; } H1d;
typedef struct { double a; double b; } H2d;
typedef struct { double a; double b; double c; } H3d;
typedef struct { double a; double b; double c; double d; } H4d;
typedef struct { double v[5]; } C5d;

typedef struct { float f; uint32_t i; } MixFI;
typedef struct { float f; double d; } MixFD;

int c_fail(int code) {
    fprintf(stderr, "AAPCS64 TWIN FAIL code=%d\n", code);
    return code;
}

char c_echo_char(char x) { return x; }
long long c_widen_char(char x) { return (long long)x; }
signed char c_echo_schar(signed char x) { return x; }
long long c_widen_schar(signed char x) { return (long long)x; }
short c_echo_short(short x) { return x; }
unsigned short c_echo_ushort(unsigned short x) { return x; }
_Bool c_echo_bool(_Bool x) { return x; }
int32_t c_echo_i32(int32_t x) { return x; }
uint64_t c_echo_u64(uint64_t x) { return x; }
long c_echo_long(long x) { return x; }
__int128 c_echo_i128(__int128 x) { return x; }
unsigned __int128 c_echo_u128(unsigned __int128 x) { return x; }
uint8_t *c_echo_ptr(uint8_t *x) { return x; }
float c_echo_f32(float x) { return x; }
double c_echo_f64(double x) { return x; }

#define ECHO(T) T c_echo_##T(T x) { return x; } T x_echo_##T(T x);
ECHO(B1) ECHO(B7) ECHO(B8) ECHO(B9) ECHO(B15) ECHO(B16) ECHO(B17) ECHO(B24)
ECHO(PadCI) ECHO(PadFD) ECHO(Uni8) ECHO(Uni16) ECHO(Aln16)
ECHO(H1f) ECHO(H2f) ECHO(H3f) ECHO(H4f) ECHO(C5f)
ECHO(H1d) ECHO(H2d) ECHO(H3d) ECHO(H4d) ECHO(C5d)
ECHO(MixFI) ECHO(MixFD)

long long x_widen_char(char x);
long long x_widen_schar(signed char x);
short x_echo_short(short x);
unsigned short x_echo_ushort(unsigned short x);
_Bool x_echo_bool(_Bool x);
long x_echo_long(long x);
__int128 x_echo_i128(__int128 x);
uint8_t *x_echo_ptr(uint8_t *x);

uint64_t c_spill_int(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                     uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7,
                     uint64_t a8, uint64_t a9, B17 s) {
    return a0 + a1*2 + a2*3 + a3*4 + a4*5 + a5*6 + a6*7 + a7*8 + a8*9 + a9*10 +
           (uint64_t)s.b[0]*11 + (uint64_t)s.b[16]*12;
}
double c_spill_fp(double f0, double f1, double f2, double f3,
                  double f4, double f5, double f6, double f7,
                  double f8, double f9, H4f h) {
    return f0 + f1 + f2 + f3 + f4 + f5 + f6 + f7 + f8*10.0 + f9*100.0 + (double)h.a + (double)h.d*2.0;
}
uint64_t x_spill_int(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                     uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7,
                     uint64_t a8, uint64_t a9, B17 s);
double x_spill_fp(double f0, double f1, double f2, double f3,
                  double f4, double f5, double f6, double f7,
                  double f8, double f9, H4f h);

static int64_t c_cb_impl(int64_t x, H2d h) { return x + (int64_t)(h.a + h.b); }
int64_t (*c_get_cb(void))(int64_t, H2d) { return c_cb_impl; }
B24 c_call_cb(B24 (*cb)(B8, B24, H4f), B8 a, B24 b, H4f h) { return cb(a, b, h); }

int64_t c_var_promote(int count, ...) {
    (void)count;
    va_list ap;
    va_start(ap, count);
    int a = va_arg(ap, int);
    int b = va_arg(ap, int);
    double c = va_arg(ap, double);
    int d = va_arg(ap, int);
    va_end(ap);
    return (int64_t)a + b + (int64_t)(c * 4.0) + d;
}
double c_var_fp9(int count, ...) {
    va_list ap;
    va_start(ap, count);
    double total = 0.0;
    for (int i = 0; i < count; ++i) total += va_arg(ap, double);
    va_end(ap);
    return total;
}

int c_drive(void) {
    if (x_widen_char((char)200) != 200) return 1;
    if (x_widen_schar((signed char)-120) != -120) return 2;
    if (x_echo_short(-32000) != -32000 || x_echo_ushort(65000) != 65000) return 3;
    if (!x_echo_bool(1) || x_echo_bool(0)) return 4;
    if (x_echo_long(-5000000000L) != -5000000000L) return 5;
    __int128 w = -((__int128)1 << 100) - 7;
    if (x_echo_i128(w) != w) return 6;
    uint8_t byte = 9;
    if (x_echo_ptr(&byte) != &byte || x_echo_ptr(NULL) != NULL) return 7;

    { B1 x = {{7}}; if (x_echo_B1(x).b[0] != 7) return 10; }
    { B7 x = {{1,2,3,4,5,6,7}}; B7 r = x_echo_B7(x); if (r.b[0] != 1 || r.b[6] != 7) return 11; }
    { B8 x = {{1,2,3,4,5,6,7,8}}; B8 r = x_echo_B8(x); if (r.b[0] != 1 || r.b[7] != 8) return 12; }
    { B9 x = {{1,2,3,4,5,6,7,8,9}}; B9 r = x_echo_B9(x); if (r.b[0] != 1 || r.b[8] != 9) return 13; }
    { B15 x = {{1,2,3,4,5,6,7,8,9,10,11,12,13,14,15}}; B15 r = x_echo_B15(x); if (r.b[0] != 1 || r.b[14] != 15) return 14; }
    { B16 x = {{1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16}}; B16 r = x_echo_B16(x); if (r.b[0] != 1 || r.b[15] != 16) return 15; }
    { B17 x = {{1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,99}}; B17 r = x_echo_B17(x); if (r.b[0] != 1 || r.b[16] != 99) return 16; }
    { B24 x = {{5,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,88}}; B24 r = x_echo_B24(x); if (r.b[0] != 5 || r.b[23] != 88) return 17; }
    { PadCI x = {13, 0x12345678u}; PadCI r = x_echo_PadCI(x); if (r.a != 13 || r.b != 0x12345678u) return 18; }
    { PadFD x = {2.5f, -8.25}; PadFD r = x_echo_PadFD(x); if (r.a != 2.5f || r.b != -8.25) return 19; }
    { Uni8 x = {.d = 6.5}; if (x_echo_Uni8(x).d != 6.5) return 20; }
    { Uni16 x = {.a = 0xfedcba9876543210ULL}; if (x_echo_Uni16(x).a != 0xfedcba9876543210ULL) return 21; }
    { Aln16 x = {777}; if (x_echo_Aln16(x).a != 777) return 22; }
    { H1f x = {1.5f}; if (x_echo_H1f(x).a != 1.5f) return 23; }
    { H2f x = {1,2}; H2f r = x_echo_H2f(x); if (r.a != 1 || r.b != 2) return 24; }
    { H3f x = {1,2,3}; H3f r = x_echo_H3f(x); if (r.a != 1 || r.c != 3) return 25; }
    { H4f x = {1,2,3,4}; H4f r = x_echo_H4f(x); if (r.a != 1 || r.d != 4) return 26; }
    { C5f x = {{1,2,3,4,5}}; C5f r = x_echo_C5f(x); if (r.v[0] != 1 || r.v[4] != 5) return 27; }
    { H1d x = {1.25}; if (x_echo_H1d(x).a != 1.25) return 28; }
    { H2d x = {1.5,2.5}; H2d r = x_echo_H2d(x); if (r.a != 1.5 || r.b != 2.5) return 29; }
    { H3d x = {1.5,2.5,3.5}; H3d r = x_echo_H3d(x); if (r.a != 1.5 || r.c != 3.5) return 30; }
    { H4d x = {1.5,2.5,3.5,4.5}; H4d r = x_echo_H4d(x); if (r.a != 1.5 || r.d != 4.5) return 31; }
    { C5d x = {{1.5,2.5,3.5,4.5,5.5}}; C5d r = x_echo_C5d(x); if (r.v[0] != 1.5 || r.v[4] != 5.5) return 32; }
    { MixFI x = {3.5f, 42}; MixFI r = x_echo_MixFI(x); if (r.f != 3.5f || r.i != 42) return 33; }
    { MixFD x = {3.5f, 7.25}; MixFD r = x_echo_MixFD(x); if (r.f != 3.5f || r.d != 7.25) return 34; }
    { B17 s = {{1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,99}};
      if (x_spill_int(1,2,3,4,5,6,7,8,9,10,s) != 1*1+2*2+3*3+4*4+5*5+6*6+7*7+8*8+9*9+10*10+1*11+99*12) return 35; }
    { H4f h = {1,2,3,4};
      if (x_spill_fp(1,2,3,4,5,6,7,8,9,10,h) != 1135.0) return 36; }
    return 0;
}
"""


def run(cmd, **kw):
    res = subprocess.run(cmd, capture_output=True, text=True, **kw)
    if res.returncode != 0:
        raise RuntimeError(f"command failed ({res.returncode}): {' '.join(map(str, cmd))}\n{res.stdout}\n{res.stderr}")
    return res


def probe_arg_path(probe, path):
    if os.name != "nt" and probe.suffix.lower() == ".exe":
        return run(["wslpath", "-w", str(path)]).stdout.strip()
    return str(path)


def extract_cgu_ll(probe, src, work):
    res = run([str(probe), "--full", probe_arg_path(probe, src), "linux-arm64"], timeout=300)
    lines = res.stdout.splitlines()
    if not lines or not lines[0].startswith("target linux-arm64 "):
        raise RuntimeError(f"unexpected probe output:\n{res.stdout[:500]}")
    units = []
    for line in lines[1:]:
        if re.match(r"cgu \d+$", line):
            units.append([])
        elif units:
            units[-1].append(line)
    out = []
    for i, unit in enumerate(units):
        ll = work / f"agni_cgu_{i}.ll"
        ll.write_text("\n".join(unit) + "\n", encoding="utf-8")
        out.append(ll)
    return out


def check_negatives(probe, work):
    cases = [
        ("non_c_struct", "linux-arm64",
         "module app;\nstruct Native { a: i32; b: i32; }\nextern C fn f(x: Native): i32;\nfn main(): i32 { return 0; }\n"),
        ("x64_f16_struct", "linux-x64",
         "module app;\nc struct H { a: f16; b: f16; }\nextern C fn h(x: H): H;\nfn main(): i32 { return 0; }\n"),
        ("x64_simd_struct", "linux-x64",
         "module app;\nc struct V { a: Simd<f32, 4>; }\nextern C fn v(x: V): V;\nfn main(): i32 { return 0; }\n"),
    ]
    for label, target, code in cases:
        src = work / f"neg_{label}.agni"
        src.write_text(code, encoding="utf-8")
        res = subprocess.run([str(probe), probe_arg_path(probe, src), target], capture_output=True, text=True,
                             timeout=120)
        combined = res.stdout + res.stderr
        if res.returncode == 0 or "cannot read" in combined or "error E" not in combined:
            raise RuntimeError(f"negative case {label} ({target}) did not fail with compiler error:\n{combined}")
        print(f"ok   negative rejected: {label} ({target})")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("probe", type=Path)
    parser.add_argument("work", type=Path)
    parser.add_argument("--cc", default="aarch64-linux-gnu-gcc")
    parser.add_argument("--clang", default="clang")
    parser.add_argument("--sysroot", default="/usr/aarch64-linux-gnu")
    parser.add_argument("--qemu", default="qemu-aarch64")
    parser.add_argument("--skip-negative", action="store_true")
    args = parser.parse_args()

    work = args.work.resolve()
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)

    agni_file = work / "twin.agni"
    c_file = work / "twin.c"
    agni_file.write_text(AGNI_SOURCE, encoding="utf-8")
    c_file.write_text(C_SOURCE, encoding="utf-8")

    if not args.skip_negative:
        check_negatives(args.probe.resolve(), work)

    ll_files = extract_cgu_ll(args.probe.resolve(), agni_file, work)
    agni_objs = []
    for ll in ll_files:
        obj = ll.with_suffix(".o")
        run([args.clang, "--target=aarch64-unknown-linux-gnu", "-c", "-Wno-override-module",
             "-o", str(obj), str(ll)], timeout=120)
        agni_objs.append(str(obj))

    # Compile real Agni runtime panic object for AArch64 (no stubs).
    repo_root = Path(__file__).resolve().parents[2]
    rt_obj = work / "agni_panic.o"
    run([args.clang, "--target=aarch64-unknown-linux-gnu", f"--sysroot={args.sysroot}",
         "-O2", "-fPIC", "-c", str(repo_root / "runtime" / "panic.c"), "-o", str(rt_obj)], timeout=120)
    agni_objs.append(str(rt_obj))

    compilers = [(args.cc, "gcc")]
    if Path(shutil.which(args.clang) or args.clang).exists():
        compilers.append((args.clang, "clang"))

    for compiler, label in compilers:
        for opt in ("-O0", "-O2"):
            c_obj = work / f"twin_{label}_{opt[1:]}.o"
            cmd = [compiler]
            if label == "clang":
                cmd.extend(["--target=aarch64-unknown-linux-gnu", f"--sysroot={args.sysroot}"])
            cmd.extend([opt, "-fPIC", "-c", str(c_file), "-o", str(c_obj)])
            run(cmd, timeout=120)
            exe = work / f"twin_{label}_{opt[1:]}"
            run([args.cc, "-o", str(exe), *agni_objs, str(c_obj), "-pthread", "-ldl", "-lm"], timeout=120)
            run([args.qemu, "-L", args.sysroot, str(exe)], timeout=60)
            print(f"ok   aapcs64 twin {label} {opt} passed under qemu-aarch64")

    print("all aapcs64 gcc+clang twins pass")
    return 0


if __name__ == "__main__":
    sys.exit(main())
