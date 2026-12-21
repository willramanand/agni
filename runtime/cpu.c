// H7.4 (history.md#simd, spec 15 SIMD rule 8, D-H7.6): run-time CPU feature detection behind
// `std::arch::has_feature`. Included by panic.c; each function and the word sit in their own
// section, so a program that never calls has_feature links none of it. No constructor: the
// first check calls agni_cpu_detect, which fills `agni_cpu_features` (bit 63 = filled); every
// later check is one atomic load of the word in the caller (lowering/expressions.cpp).
//
// Bit i = agni_cpu_feature_names[i], the order of src/target.cpp runtime_feature_bit.
// `AGNI_CPU_FEATURES=-avx2,-fma` (hosted, read once at the first detection) removes features
// for dispatch tests; it can never add one.

#define AGNI_CPU_FILLED (UINT64_C(1) << 63)

uint64_t agni_cpu_features;

#if defined(__x86_64__) || defined(_M_X64)
static const char* const agni_cpu_feature_names[] = {
    "sse3",           "ssse3",      "sse4.1",     "sse4.2",     "popcnt",      "avx",
    "avx2",           "fma",        "f16c",       "bmi",        "bmi2",        "lzcnt",
    "movbe",          "xsave",      "avx512f",    "avx512bw",   "avx512cd",    "avx512dq",
    "avx512vl",       "avx512vnni", "aes",        "pclmul",     "sha",         "gfni",
    "vaes",           "vpclmulqdq", "rdrnd",      "rdseed",     "adx",         "cx16",
    "sahf",           "crc32",      "avx512ifma", "avx512vbmi", "avx512vbmi2", "avx512bitalg",
    "avx512fp16",     "avx512bmm",  "avx10.1",    "avx10.2",    "avxvnni",     "avxifma",
    "avxneconvert",   "sha512",     "sm3",        "sm4",        "movrs",       "avx512bf16",
    "avx512vpopcntdq"};
enum {
    AGNI_SSE3,
    AGNI_SSSE3,
    AGNI_SSE41,
    AGNI_SSE42,
    AGNI_POPCNT,
    AGNI_AVX,
    AGNI_AVX2,
    AGNI_FMA,
    AGNI_F16C,
    AGNI_BMI,
    AGNI_BMI2,
    AGNI_LZCNT,
    AGNI_MOVBE,
    AGNI_XSAVE,
    AGNI_AVX512F,
    AGNI_AVX512BW,
    AGNI_AVX512CD,
    AGNI_AVX512DQ,
    AGNI_AVX512VL,
    AGNI_AVX512VNNI,
    AGNI_AES,
    AGNI_PCLMUL,
    AGNI_SHA,
    AGNI_GFNI,
    AGNI_VAES,
    AGNI_VPCLMULQDQ,
    AGNI_RDRND,
    AGNI_RDSEED,
    AGNI_ADX,
    AGNI_CX16,
    AGNI_SAHF,
    AGNI_CRC32,
    AGNI_AVX512IFMA,
    AGNI_AVX512VBMI,
    AGNI_AVX512VBMI2,
    AGNI_AVX512BITALG,
    AGNI_AVX512FP16,
    AGNI_AVX512BMM,
    AGNI_AVX101,
    AGNI_AVX102,
    AGNI_AVXVNNI,
    AGNI_AVXIFMA,
    AGNI_AVXNECONVERT,
    AGNI_SHA512,
    AGNI_SM3,
    AGNI_SM4,
    AGNI_MOVRS,
    AGNI_AVX512BF16,
    AGNI_AVX512VPOPCNTDQ,
    AGNI_FEATURE_COUNT
};

static void crux_cpuid(uint32_t leaf, uint32_t sub, uint32_t out[4]) {
    __asm__ volatile("cpuid"
                     : "=a"(out[0]), "=b"(out[1]), "=c"(out[2]), "=d"(out[3])
                     : "a"(leaf), "c"(sub));
}

static uint64_t crux_cpu_probe(void) {
    uint64_t word = 0;
    uint32_t r[4];
    crux_cpuid(0, 0, r);
    const uint32_t max_leaf = r[0];
    crux_cpuid(1, 0, r);
    const uint32_t ecx1 = r[2];
#define AGNI_SET(cond, bit) word |= (cond) ? (UINT64_C(1) << (bit)) : 0
    AGNI_SET(ecx1 & (1u << 0), AGNI_SSE3);
    AGNI_SET(ecx1 & (1u << 1), AGNI_PCLMUL);
    AGNI_SET(ecx1 & (1u << 9), AGNI_SSSE3);
    AGNI_SET(ecx1 & (1u << 13), AGNI_CX16);
    AGNI_SET(ecx1 & (1u << 19), AGNI_SSE41);
    AGNI_SET(ecx1 & (1u << 20), AGNI_SSE42);
    AGNI_SET(ecx1 & (1u << 20), AGNI_CRC32); // LLVM Host.cpp: crc32 = sse4.2
    AGNI_SET(ecx1 & (1u << 22), AGNI_MOVBE);
    AGNI_SET(ecx1 & (1u << 23), AGNI_POPCNT);
    AGNI_SET(ecx1 & (1u << 25), AGNI_AES);
    AGNI_SET(ecx1 & (1u << 26), AGNI_XSAVE);
    AGNI_SET(ecx1 & (1u << 30), AGNI_RDRND);
    // AVX state needs OS support: OSXSAVE + XCR0 bits 1 (SSE) and 2 (AVX); AVX-512 also needs
    // bits 5-7 (opmask, ZMM0-15 upper, ZMM16-31).
    uint64_t xcr0 = 0;
    if (ecx1 & (1u << 27)) {
        uint32_t lo, hi;
        __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
        xcr0 = ((uint64_t)hi << 32) | lo;
    }
    const int avx_os = (xcr0 & 0x6) == 0x6;
#if defined(__APPLE__)
    // Darwin turns AVX-512 state on lazily at the first use, so XCR0 bits 5-7 read clear
    // until then (LLVM Host.cpp getAvailableFeatures trusts the OS here too).
    const int avx512_os = avx_os;
#else
    const int avx512_os = avx_os && (xcr0 & 0xe0) == 0xe0;
#endif
    AGNI_SET(avx_os && (ecx1 & (1u << 28)), AGNI_AVX);
    AGNI_SET(avx_os && (ecx1 & (1u << 12)), AGNI_FMA);
    AGNI_SET(avx_os && (ecx1 & (1u << 29)), AGNI_F16C);
    if (max_leaf >= 7) {
        crux_cpuid(7, 0, r);
        const uint32_t ebx7 = r[1], ecx7 = r[2];
        AGNI_SET(ebx7 & (1u << 3), AGNI_BMI);
        AGNI_SET(avx_os && (ebx7 & (1u << 5)), AGNI_AVX2);
        AGNI_SET(ebx7 & (1u << 8), AGNI_BMI2);
        AGNI_SET(avx512_os && (ebx7 & (1u << 16)), AGNI_AVX512F);
        AGNI_SET(avx512_os && (ebx7 & (1u << 17)), AGNI_AVX512DQ);
        AGNI_SET(ebx7 & (1u << 18), AGNI_RDSEED);
        AGNI_SET(ebx7 & (1u << 19), AGNI_ADX);
        AGNI_SET(avx512_os && (ebx7 & (1u << 28)), AGNI_AVX512CD);
        AGNI_SET(ebx7 & (1u << 29), AGNI_SHA);
        AGNI_SET(avx512_os && (ebx7 & (1u << 30)), AGNI_AVX512BW);
        AGNI_SET(avx512_os && (ebx7 & (1u << 31)), AGNI_AVX512VL);
        AGNI_SET(ecx7 & (1u << 8), AGNI_GFNI);
        AGNI_SET(avx_os && (ecx7 & (1u << 9)), AGNI_VAES);
        AGNI_SET(avx_os && (ecx7 & (1u << 10)), AGNI_VPCLMULQDQ);
        AGNI_SET(avx512_os && (ecx7 & (1u << 11)), AGNI_AVX512VNNI);
        AGNI_SET(avx512_os && (ecx7 & (1u << 14)), AGNI_AVX512VPOPCNTDQ);
        // Bits per clang cpuid.h / LLVM Host.cpp getAvailableFeatures.
        const uint32_t edx7 = r[3];
        const uint32_t max_sub7 = r[0];
        AGNI_SET(avx512_os && (ebx7 & (1u << 21)), AGNI_AVX512IFMA);
        AGNI_SET(avx512_os && (ecx7 & (1u << 1)), AGNI_AVX512VBMI);
        AGNI_SET(avx512_os && (ecx7 & (1u << 6)), AGNI_AVX512VBMI2);
        AGNI_SET(avx512_os && (ecx7 & (1u << 12)), AGNI_AVX512BITALG);
        AGNI_SET(avx512_os && (edx7 & (1u << 23)), AGNI_AVX512FP16);
        if (max_sub7 >= 1) {
            crux_cpuid(7, 1, r);
            const uint32_t eax71 = r[0], edx71 = r[3];
            AGNI_SET(avx_os && (eax71 & (1u << 0)), AGNI_SHA512);
            AGNI_SET(avx_os && (eax71 & (1u << 1)), AGNI_SM3);
            AGNI_SET(avx_os && (eax71 & (1u << 2)), AGNI_SM4);
            AGNI_SET(avx_os && (eax71 & (1u << 4)), AGNI_AVXVNNI);
            AGNI_SET(avx512_os && (eax71 & (1u << 5)), AGNI_AVX512BF16);
            AGNI_SET(avx_os && (eax71 & (1u << 23)), AGNI_AVXIFMA);
            AGNI_SET(eax71 & (1u << 31), AGNI_MOVRS);
            AGNI_SET(avx_os && (edx71 & (1u << 5)), AGNI_AVXNECONVERT);
            // AVX10: 7.1 EDX bit 19, version = leaf 0x24 EBX[7:0].
            if (avx512_os && (edx71 & (1u << 19)) && max_leaf >= 0x24) {
                crux_cpuid(0x24, 0, r);
                const uint32_t version = r[1] & 0xff;
                AGNI_SET(version >= 1, AGNI_AVX101);
                AGNI_SET(version >= 2, AGNI_AVX102);
            }
        }
    }
    crux_cpuid(0x80000000u, 0, r);
    const uint32_t max_ext = r[0];
    if (max_ext >= 0x80000001u) {
        crux_cpuid(0x80000001u, 0, r);
        AGNI_SET(r[2] & (1u << 0), AGNI_SAHF);
        AGNI_SET(r[2] & (1u << 5), AGNI_LZCNT);
    }
    if (max_ext >= 0x80000021u) {
        crux_cpuid(0x80000021u, 0, r);
        AGNI_SET(avx512_os && (r[0] & (1u << 23)), AGNI_AVX512BMM);
    }
#undef AGNI_SET
    return word;
}

// A feature whose prerequisite is gone is gone too (src/target.cpp feature_rows implies), so
// `-avx` also clears avx2 / fma / .. and a guard never proves an impossible CPU.
static const uint8_t crux_cpu_requires[][2] = {{AGNI_SSSE3, AGNI_SSE3},
                                               {AGNI_SSE41, AGNI_SSSE3},
                                               {AGNI_SSE42, AGNI_SSE41},
                                               {AGNI_AVX, AGNI_SSE42},
                                               {AGNI_AVX, AGNI_XSAVE},
                                               {AGNI_SSE42, AGNI_POPCNT},
                                               {AGNI_AVX2, AGNI_AVX},
                                               {AGNI_FMA, AGNI_AVX},
                                               {AGNI_F16C, AGNI_AVX},
                                               {AGNI_AVX512F, AGNI_AVX2},
                                               {AGNI_AVX512F, AGNI_FMA},
                                               {AGNI_AVX512F, AGNI_F16C},
                                               {AGNI_AVX512BW, AGNI_AVX512F},
                                               {AGNI_AVX512CD, AGNI_AVX512F},
                                               {AGNI_AVX512DQ, AGNI_AVX512F},
                                               {AGNI_AVX512VL, AGNI_AVX512F},
                                               {AGNI_AVX512VNNI, AGNI_AVX512F},
                                               {AGNI_VAES, AGNI_AVX2},
                                               {AGNI_VAES, AGNI_AES},
                                               {AGNI_VPCLMULQDQ, AGNI_AVX},
                                               {AGNI_VPCLMULQDQ, AGNI_PCLMUL},
                                               {AGNI_SSE42, AGNI_CRC32},
                                               {AGNI_AVX512IFMA, AGNI_AVX512F},
                                               {AGNI_AVX512VBMI, AGNI_AVX512BW},
                                               {AGNI_AVX512VBMI2, AGNI_AVX512BW},
                                               {AGNI_AVX512BITALG, AGNI_AVX512BW},
                                               {AGNI_AVX512FP16, AGNI_AVX512BW},
                                               {AGNI_AVX512BMM, AGNI_AVX512BW},
                                               {AGNI_AVX101, AGNI_AVX512CD},
                                               {AGNI_AVX101, AGNI_AVX512VBMI},
                                               {AGNI_AVX101, AGNI_AVX512IFMA},
                                               {AGNI_AVX101, AGNI_AVX512VNNI},
                                               {AGNI_AVX101, AGNI_AVX512VBMI2},
                                               {AGNI_AVX101, AGNI_AVX512BITALG},
                                               {AGNI_AVX101, AGNI_AVX512FP16},
                                               {AGNI_AVX101, AGNI_AVX512VL},
                                               {AGNI_AVX101, AGNI_AVX512DQ},
                                               {AGNI_AVX101, AGNI_AVX512BF16},
                                               {AGNI_AVX101, AGNI_AVX512VPOPCNTDQ},
                                               {AGNI_AVX512BF16, AGNI_AVX512BW},
                                               {AGNI_AVX512VPOPCNTDQ, AGNI_AVX512F},
                                               {AGNI_AVX102, AGNI_AVX101},
                                               {AGNI_AVXVNNI, AGNI_AVX2},
                                               {AGNI_AVXIFMA, AGNI_AVX2},
                                               {AGNI_AVXNECONVERT, AGNI_AVX2},
                                               {AGNI_SHA512, AGNI_AVX2},
                                               {AGNI_SM3, AGNI_AVX},
                                               {AGNI_SM4, AGNI_AVX2}};
#define AGNI_CPU_DETECTS 1

#elif defined(__aarch64__) || defined(_M_ARM64)
// H7.4 slice 2: Linux getauxval(AT_HWCAP), Apple sysctlbyname, Windows
// IsProcessorFeaturePresent. Freestanding: no target yet (hardening-debt H7.4 slice 2).
#if defined(__linux__)
#include <sys/auxv.h>
#elif defined(__APPLE__)
#include <sys/sysctl.h>
#endif
static const char* const agni_cpu_feature_names[] = {
    "fp-armv8", "neon", "crc", "aes", "sha2", "lse", "rdm", "dotprod", "fullfp16", "rcpc"};
enum {
    AGNI_FP,
    AGNI_NEON,
    CRUX_CRC,
    AGNI_AES,
    AGNI_SHA2,
    AGNI_LSE,
    AGNI_RDM,
    AGNI_DOTPROD,
    AGNI_FULLFP16,
    AGNI_RCPC,
    AGNI_FEATURE_COUNT
};

#if defined(__APPLE__)
static int agni_sysctl_flag(const char* name) {
    int value = 0;
    size_t size = sizeof value;
    return sysctlbyname(name, &value, &size, NULL, 0) == 0 && value != 0;
}
#endif

static uint64_t crux_cpu_probe(void) {
    uint64_t word = 0;
#define AGNI_SET(cond, bit) word |= (cond) ? (UINT64_C(1) << (bit)) : 0
#if defined(__linux__)
    // arch/arm64/include/uapi/asm/hwcap.h
    const unsigned long hw = getauxval(AT_HWCAP);
    AGNI_SET(hw & (1ul << 0), AGNI_FP);
    AGNI_SET(hw & (1ul << 1), AGNI_NEON);
    AGNI_SET((hw & (1ul << 3)) && (hw & (1ul << 4)), AGNI_AES);  // AES + PMULL
    AGNI_SET((hw & (1ul << 5)) && (hw & (1ul << 6)), AGNI_SHA2); // SHA1 + SHA2
    AGNI_SET(hw & (1ul << 7), CRUX_CRC);
    AGNI_SET(hw & (1ul << 8), AGNI_LSE);
    AGNI_SET((hw & (1ul << 9)) && (hw & (1ul << 10)), AGNI_FULLFP16); // FPHP + ASIMDHP
    AGNI_SET(hw & (1ul << 12), AGNI_RDM);
    AGNI_SET(hw & (1ul << 15), AGNI_RCPC);
    AGNI_SET(hw & (1ul << 20), AGNI_DOTPROD);
#elif defined(__APPLE__)
    AGNI_SET(1, AGNI_FP); // every Apple arm64 CPU has FP + AdvSIMD
    AGNI_SET(1, AGNI_NEON);
    AGNI_SET(agni_sysctl_flag("hw.optional.arm.FEAT_AES") &&
                 agni_sysctl_flag("hw.optional.arm.FEAT_PMULL"),
             AGNI_AES);
    AGNI_SET(agni_sysctl_flag("hw.optional.arm.FEAT_SHA1") &&
                 agni_sysctl_flag("hw.optional.arm.FEAT_SHA256"),
             AGNI_SHA2);
    AGNI_SET(agni_sysctl_flag("hw.optional.armv8_crc32"), CRUX_CRC);
    AGNI_SET(agni_sysctl_flag("hw.optional.arm.FEAT_LSE"), AGNI_LSE);
    AGNI_SET(agni_sysctl_flag("hw.optional.arm.FEAT_RDM"), AGNI_RDM);
    AGNI_SET(agni_sysctl_flag("hw.optional.arm.FEAT_DotProd"), AGNI_DOTPROD);
    AGNI_SET(agni_sysctl_flag("hw.optional.arm.FEAT_FP16"), AGNI_FULLFP16);
    AGNI_SET(agni_sysctl_flag("hw.optional.arm.FEAT_LRCPC"), AGNI_RCPC);
#elif defined(_WIN32)
    // winnt.h PF_ARM_* numbers; Windows on Arm requires FP + AdvSIMD. No PF_ value names
    // RDM / FP16 yet: they stay undetected (false), never guessed.
    AGNI_SET(1, AGNI_FP);
    AGNI_SET(1, AGNI_NEON);
    AGNI_SET(IsProcessorFeaturePresent(30), AGNI_AES);     // PF_ARM_V8_CRYPTO_INSTRUCTIONS
    AGNI_SET(IsProcessorFeaturePresent(30), AGNI_SHA2);    // (AES, PMULL, SHA1, SHA2)
    AGNI_SET(IsProcessorFeaturePresent(31), CRUX_CRC);     // PF_ARM_V8_CRC32_INSTRUCTIONS
    AGNI_SET(IsProcessorFeaturePresent(34), AGNI_LSE);     // PF_ARM_V81_ATOMIC_INSTRUCTIONS
    AGNI_SET(IsProcessorFeaturePresent(43), AGNI_DOTPROD); // PF_ARM_V82_DP_INSTRUCTIONS
    AGNI_SET(IsProcessorFeaturePresent(45), AGNI_RCPC);    // PF_ARM_V83_LRCPC_INSTRUCTIONS
#endif
#undef AGNI_SET
    return word;
}

static const uint8_t crux_cpu_requires[][2] = {{AGNI_NEON, AGNI_FP},      {AGNI_AES, AGNI_NEON},
                                               {AGNI_SHA2, AGNI_NEON},    {AGNI_RDM, AGNI_NEON},
                                               {AGNI_DOTPROD, AGNI_NEON}, {AGNI_FULLFP16, AGNI_FP}};
#define AGNI_CPU_DETECTS 1
#endif

#ifdef AGNI_CPU_DETECTS
// D-H7.6: `-name` entries of AGNI_CPU_FEATURES clear their bit; anything else is ignored.
// Then every feature missing a prerequisite is cleared (to a fixed point).
static uint64_t crux_cpu_override(uint64_t word) {
    char text[1024];
    const char* env = NULL;
#ifdef _WIN32
    const DWORD n = GetEnvironmentVariableA("AGNI_CPU_FEATURES", text, sizeof text);
    if (n > 0 && n < sizeof text) {
        env = text;
    }
#else
    env = getenv("AGNI_CPU_FEATURES");
    (void)text;
#endif
    while (env && *env) {
        const char* end = env;
        while (*end && *end != ',') {
            ++end;
        }
        if (*env == '-') {
            const size_t len = (size_t)(end - env - 1);
            for (int i = 0; i < AGNI_FEATURE_COUNT; ++i) {
                if (strlen(agni_cpu_feature_names[i]) == len &&
                    memcmp(agni_cpu_feature_names[i], env + 1, len) == 0) {
                    word &= ~(UINT64_C(1) << i);
                }
            }
        }
        env = *end ? end + 1 : end;
    }
    for (int changed = 1; changed;) {
        changed = 0;
        for (size_t i = 0; i < sizeof crux_cpu_requires / sizeof crux_cpu_requires[0]; ++i) {
            const uint64_t bit = UINT64_C(1) << crux_cpu_requires[i][0];
            if ((word & bit) && !(word & (UINT64_C(1) << crux_cpu_requires[i][1]))) {
                word &= ~bit;
                changed = 1;
            }
        }
    }
    return word;
}
#endif

// Fills the word once per race (every racer stores the same value) and returns it.
uint64_t agni_cpu_detect(void) {
    uint64_t word = __atomic_load_n(&agni_cpu_features, __ATOMIC_ACQUIRE);
    if (word != 0) {
        return word;
    }
#ifdef AGNI_CPU_DETECTS
    word = crux_cpu_override(crux_cpu_probe());
#endif
    word |= AGNI_CPU_FILLED;
    __atomic_store_n(&agni_cpu_features, word, __ATOMIC_RELEASE);
    return word;
}
