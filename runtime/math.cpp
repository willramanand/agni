// H7.7 (D-H7.10, D920): one correctly-rounded math function per object, wrapping the
// vendored LLVM libc implementation (third_party/llvm-libc, Apache-2.0 WITH LLVM-exception).
// CMakeLists.txt compiles this file once per AGNI_MATH_FUNCTIONS entry with
//   -include shared/math/<name>.h -DAGNI_MATH_NAME=<name> -DAGNI_MATH_KIND=<kind>
// and archives the objects into builtins.a, so a program links only the functions it calls.
// Symbols are agni_math_<name>: LLVM never folds them with the host libm (no libcall names).
// Built freestanding: no errno, no fenv, no TLS, no C++ runtime (history.md#simd H7.7 stop rule).

#define AGNI_MATH_CAT2(a, b) a##b
#define AGNI_MATH_CAT(a, b) AGNI_MATH_CAT2(a, b)
#define AGNI_MATH_SYMBOL AGNI_MATH_CAT(agni_math_, AGNI_MATH_NAME)

#define AGNI_MATH_F32_1 1
#define AGNI_MATH_F32_2 2
#define AGNI_MATH_F64_1 3
#define AGNI_MATH_F64_2 4
#define AGNI_MATH_F32_SINCOS 5
#define AGNI_MATH_F64_SINCOS 6
#define AGNI_MATH_CORE_MATH 7
#define AGNI_MATH_F32_FMA 8
#define AGNI_MATH_F64_FMA 9

#if AGNI_MATH_KIND == AGNI_MATH_F32_1
extern "C" float AGNI_MATH_SYMBOL(float x)
{
    return LIBC_NAMESPACE::shared::AGNI_MATH_NAME(x);
}
#elif AGNI_MATH_KIND == AGNI_MATH_F32_2
extern "C" float AGNI_MATH_SYMBOL(float x, float y)
{
    return LIBC_NAMESPACE::shared::AGNI_MATH_NAME(x, y);
}
#elif AGNI_MATH_KIND == AGNI_MATH_F64_1
extern "C" double AGNI_MATH_SYMBOL(double x)
{
    return LIBC_NAMESPACE::shared::AGNI_MATH_NAME(x);
}
#elif AGNI_MATH_KIND == AGNI_MATH_F64_2
extern "C" double AGNI_MATH_SYMBOL(double x, double y)
{
    return LIBC_NAMESPACE::shared::AGNI_MATH_NAME(x, y);
}
#elif AGNI_MATH_KIND == AGNI_MATH_F32_SINCOS
extern "C" void AGNI_MATH_SYMBOL(float x, float* sin_out, float* cos_out)
{
    LIBC_NAMESPACE::shared::AGNI_MATH_NAME(x, sin_out, cos_out);
}
#elif AGNI_MATH_KIND == AGNI_MATH_F64_SINCOS
extern "C" void AGNI_MATH_SYMBOL(double x, double* sin_out, double* cos_out)
{
    LIBC_NAMESPACE::shared::AGNI_MATH_NAME(x, sin_out, cos_out);
}
#elif AGNI_MATH_KIND == AGNI_MATH_CORE_MATH
// H7.7f (D923 overruled, D930): f64 sinh / cosh / tanh / asinh / acosh / atanh, which LLVM
// libc lacks, from the vendored CORE-MATH sources (third_party/core-math, MIT, correctly rounded).
// The C file compiles inside this C++ TU so that its `__builtin_fma` becomes LLVM libc's
// fputil::fma (the FMA instruction where the target has one, else the exact software fma): no `fma`
// libcall, no libm. CMake passes `-Dcr_<name>=agni_math_<name>`, so the entry point is the member
// symbol.
#include "src/__support/FPUtil/FMA.h"
#define __builtin_fma(x, y, z) LIBC_NAMESPACE::fputil::fma<double, double>(x, y, z)
#define AGNI_MATH_STR2(x) #x
#define AGNI_MATH_STR(x) AGNI_MATH_STR2(x)
extern "C"
{
#include AGNI_MATH_STR(AGNI_MATH_NAME.c) // -I third_party/core-math/src/binary64/<name>
}
#elif AGNI_MATH_KIND == AGNI_MATH_F32_FMA || AGNI_MATH_KIND == AGNI_MATH_F64_FMA
// D931: `mul_add` on a target without the FMA instruction (x86-64 below v3) calls this exact
// software fma (LLVM libc fputil::fma) instead of the libm `fma` llvm.fma lowers to: Linux
// programs link no libm.
#include "src/__support/FPUtil/FMA.h"
#if AGNI_MATH_KIND == AGNI_MATH_F32_FMA
extern "C" float AGNI_MATH_SYMBOL(float x, float y, float z)
{
    return LIBC_NAMESPACE::fputil::fma<float>(x, y, z);
}
#else
extern "C" double AGNI_MATH_SYMBOL(double x, double y, double z)
{
    return LIBC_NAMESPACE::fputil::fma<double>(x, y, z);
}
#endif
#else
#error "runtime/math.cpp: AGNI_MATH_KIND must name a signature"
#endif
