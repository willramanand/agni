#include "package/CoffRuntime.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <ios>
#include <istream>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "base/Hash.hpp"

namespace Agni::Project::Internal
{
namespace
{

auto ReadLe16(const unsigned char* p) -> uint16_t
{
    return static_cast<uint16_t>(p[0]) | static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8U);
}

auto ReadLe32(const unsigned char* p) -> uint32_t
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8U) | (static_cast<uint32_t>(p[2]) << 16U) |
           (static_cast<uint32_t>(p[3]) << 24U);
}

auto ReadExactAt(std::istream& in, uint64_t offset, void* dst, size_t len, uint64_t limit) -> bool
{
    if (offset > limit || len > limit - offset ||
        offset > static_cast<uint64_t>(std::numeric_limits<std::streamoff>::max()))
    {
        return false;
    }
    in.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!in)
    {
        return false;
    }
    in.read(static_cast<char*>(dst), static_cast<std::streamsize>(len));
    return !in.bad() && !in.fail() && static_cast<size_t>(in.gcount()) == len;
}

// Matches an import symbol name (with `__imp_` already stripped) against UCRT /
// vcruntime dynamic-CRT runtime exports. Win32 API and user DLL symbols
// (`CreateFileW`, `GetLastError`, `foo`) never match.
auto MatchesCrtSymbol(std::string_view s) -> bool
{
    if (s.starts_with("__acrt_") || s.starts_with("__vcrt_") || s.starts_with("__stdio_common_") ||
        s.starts_with("__conio_common_") || s.starts_with("__C_specific_handler") || s.starts_with("__Cxx") ||
        s.starts_with("_Cxx") || s.starts_with("__std_exception_") || s.starts_with("__std_type_info_") ||
        s == "__std_terminate" || s.starts_with("__p___") || s.starts_with("__p__") || s.starts_with("___lc_") ||
        s.starts_with("___mb_cur_max") || s.starts_with("__scrt_") || s.starts_with("__telemetry_main_"))
    {
        return true;
    }
    static constexpr std::string_view k_CrtSymbols[] = {
        "_CreateFrameInfo",
        "_Exit",
        "_FindAndUnlinkFrame",
        "_IsExceptionObjectToBeDestroyed",
        "__AdjustPointer",
        "__BuildCatchObject",
        "__BuildCatchObjectHelper",
        "__DestructExceptionObject",
        "__FrameUnwindFilter",
        "__NLG_Dispatch2",
        "__NLG_Return2",
        "__RTCastToVoid",
        "__RTDynamicCast",
        "__RTtypeid",
        "__TypeMatch",
        "__current_exception",
        "__current_exception_context",
        "__doserrno",
        "__intrinsic_setjmp",
        "__intrinsic_setjmpex",
        "__iob_func",
        "__processing_throw",
        "__pxcptinfoptrs",
        "__report_gsfailure",
        "__setusermatherr",
        "__sys_errlist",
        "__sys_nerr",
        "__threadhandle",
        "__threadid",
        "__uncaught_exception",
        "__uncaught_exceptions",
        "_access",
        "_access_s",
        "_aligned_free",
        "_aligned_malloc",
        "_aligned_msize",
        "_aligned_offset_malloc",
        "_aligned_offset_realloc",
        "_aligned_offset_recalloc",
        "_aligned_realloc",
        "_aligned_recalloc",
        "_assert",
        "_atoi64",
        "_beginthread",
        "_beginthreadex",
        "_byteswap_uint64",
        "_byteswap_ulong",
        "_byteswap_ushort",
        "_c_exit",
        "_callnewh",
        "_calloc_base",
        "_cexit",
        "_chdir",
        "_chmod",
        "_chsize",
        "_chsize_s",
        "_clearfp",
        "_close",
        "_commit",
        "_configure_narrow_argv",
        "_configure_wide_argv",
        "_control87",
        "_controlfp",
        "_controlfp_s",
        "_copysign",
        "_copysignf",
        "_create_locale",
        "_crt_at_quick_exit",
        "_crt_atexit",
        "_dup",
        "_dup2",
        "_endthread",
        "_endthreadex",
        "_eof",
        "_errno",
        "_execute_onexit_table",
        "_exit",
        "_expand",
        "_expand_base",
        "_fdopen",
        "_fileno",
        "_finite",
        "_finitef",
        "_fpclass",
        "_fpclassf",
        "_fpreset",
        "_free_base",
        "_free_locale",
        "_fseeki64",
        "_fsopen",
        "_fstat",
        "_fstat32",
        "_fstat32i64",
        "_fstat64",
        "_fstat64i32",
        "_ftelli64",
        "_fullpath",
        "_get_doserrno",
        "_get_errno",
        "_get_initial_narrow_environment",
        "_get_initial_wide_environment",
        "_get_narrow_winmain_command_line",
        "_get_osfhandle",
        "_get_purecall_handler",
        "_get_wide_winmain_command_line",
        "_getcwd",
        "_gmtime32",
        "_gmtime64",
        "_hypot",
        "_hypotf",
        "_initialize_narrow_environment",
        "_initialize_onexit_table",
        "_initialize_wide_environment",
        "_initterm",
        "_initterm_e",
        "_invalid_parameter",
        "_invalid_parameter_noinfo",
        "_invalid_parameter_noinfo_noreturn",
        "_invoke_watson",
        "_isatty",
        "_isnan",
        "_isnanf",
        "_local_unwind",
        "_localtime32",
        "_localtime64",
        "_lock_file",
        "_lock_locales",
        "_lrotl",
        "_lrotr",
        "_lseek",
        "_lseeki64",
        "_malloc_base",
        "_mkdir",
        "_mktime32",
        "_mktime64",
        "_msize",
        "_msize_base",
        "_open",
        "_open_osfhandle",
        "_pclose",
        "_popen",
        "_purecall",
        "_putenv",
        "_putenv_s",
        "_query_new_handler",
        "_query_new_mode",
        "_read",
        "_realloc_base",
        "_recalloc",
        "_recalloc_base",
        "_register_onexit_function",
        "_rmdir",
        "_rotl",
        "_rotl64",
        "_rotr",
        "_rotr64",
        "_set_controlfp",
        "_set_doserrno",
        "_set_errno",
        "_set_new_handler",
        "_set_new_mode",
        "_set_purecall_handler",
        "_set_se_translator",
        "_setjmp",
        "_setjmpex",
        "_snprintf",
        "_snwprintf",
        "_sopen",
        "_sopen_s",
        "_stat",
        "_stat32",
        "_stat32i64",
        "_stat64",
        "_stat64i32",
        "_strdup",
        "_strerror",
        "_stricmp",
        "_strnicmp",
        "_time32",
        "_time64",
        "_unlink",
        "_unlock_file",
        "_unlock_locales",
        "_vsnprintf",
        "_vsnwprintf",
        "_waccess",
        "_waccess_s",
        "_wassert",
        "_wchdir",
        "_wchmod",
        "_wcsdup",
        "_wcserror",
        "_wcserror_s",
        "_wcsicmp",
        "_wcsnicmp",
        "_wfdopen",
        "_wfsopen",
        "_wfullpath",
        "_wgetcwd",
        "_wgetenv",
        "_wgetenv_s",
        "_wmkdir",
        "_wopen",
        "_wperror",
        "_wpopen",
        "_wputenv",
        "_wputenv_s",
        "_write",
        "_wrmdir",
        "_wsetlocale",
        "_wsopen",
        "_wsopen_s",
        "_wstat",
        "_wstat32",
        "_wstat32i64",
        "_wstat64",
        "_wstat64i32",
        "_wsystem",
        "_wtof",
        "_wtoi",
        "_wtoi64",
        "_wtol",
        "_wtoll",
        "_wunlink",
        "abort",
        "abs",
        "acos",
        "acosf",
        "acosh",
        "acoshf",
        "asin",
        "asinf",
        "asinh",
        "asinhf",
        "at_quick_exit",
        "atan",
        "atan2",
        "atan2f",
        "atanf",
        "atanh",
        "atanhf",
        "atexit",
        "atof",
        "atoi",
        "atol",
        "atoll",
        "bsearch",
        "bsearch_s",
        "call_once",
        "calloc",
        "cbrt",
        "cbrtf",
        "ceil",
        "ceilf",
        "clearerr",
        "clearerr_s",
        "clock",
        "cnd_broadcast",
        "cnd_destroy",
        "cnd_init",
        "cnd_signal",
        "cnd_wait",
        "copysign",
        "copysignf",
        "cos",
        "cosf",
        "cosh",
        "coshf",
        "difftime",
        "div",
        "erf",
        "erfc",
        "erfcf",
        "erff",
        "exit",
        "exp",
        "exp2",
        "exp2f",
        "expf",
        "expm1",
        "expm1f",
        "fabs",
        "fabsf",
        "fclose",
        "fdim",
        "fdimf",
        "feof",
        "ferror",
        "fflush",
        "fgetc",
        "fgetpos",
        "fgets",
        "fgetwc",
        "fgetws",
        "floor",
        "floorf",
        "fma",
        "fmaf",
        "fmax",
        "fmaxf",
        "fmin",
        "fminf",
        "fmod",
        "fmodf",
        "fopen",
        "fopen_s",
        "fprintf",
        "fputc",
        "fputs",
        "fputwc",
        "fputws",
        "fread",
        "fread_s",
        "free",
        "freopen",
        "freopen_s",
        "frexp",
        "fscanf",
        "fseek",
        "fsetpos",
        "ftell",
        "fwprintf",
        "fwrite",
        "getc",
        "getchar",
        "getenv",
        "getenv_s",
        "gets",
        "gets_s",
        "getwc",
        "getwchar",
        "gmtime",
        "hypot",
        "hypotf",
        "ilogb",
        "ilogbf",
        "imaxabs",
        "imaxdiv",
        "isalnum",
        "isalpha",
        "isblank",
        "iscntrl",
        "isdigit",
        "isgraph",
        "islower",
        "isprint",
        "ispunct",
        "isspace",
        "isupper",
        "iswalnum",
        "iswalpha",
        "iswblank",
        "iswcntrl",
        "iswdigit",
        "iswgraph",
        "iswlower",
        "iswprint",
        "iswpunct",
        "iswspace",
        "iswupper",
        "iswxdigit",
        "isxdigit",
        "labs",
        "ldexp",
        "ldiv",
        "lgamma",
        "lgammaf",
        "llabs",
        "lldiv",
        "llrint",
        "llrintf",
        "llround",
        "llroundf",
        "localeconv",
        "localtime",
        "log",
        "log10",
        "log10f",
        "log1p",
        "log1pf",
        "log2",
        "log2f",
        "logb",
        "logbf",
        "logf",
        "longjmp",
        "lround",
        "lroundf",
        "malloc",
        "mblen",
        "mbrlen",
        "mbrtoc16",
        "mbrtoc32",
        "mbrtowc",
        "mbsrtowcs",
        "mbtowc",
        "memchr",
        "memcmp",
        "memcpy",
        "memcpy_s",
        "memmove",
        "memmove_s",
        "memset",
        "mktime",
        "modf",
        "modff",
        "mtx_destroy",
        "mtx_init",
        "mtx_lock",
        "mtx_trylock",
        "mtx_unlock",
        "nan",
        "nanf",
        "nearbyint",
        "nearbyintf",
        "nextafter",
        "nextafterf",
        "nexttoward",
        "nexttowardf",
        "perror",
        "pow",
        "powf",
        "printf",
        "putc",
        "putchar",
        "puts",
        "putwc",
        "putwchar",
        "qsort",
        "qsort_s",
        "quick_exit",
        "raise",
        "rand",
        "rand_s",
        "realloc",
        "remainder",
        "remainderf",
        "remove",
        "remquo",
        "remquof",
        "rename",
        "rewind",
        "rint",
        "rintf",
        "round",
        "roundf",
        "scalbln",
        "scalblnf",
        "scalbn",
        "scalbnf",
        "scanf",
        "set_terminate",
        "setbuf",
        "setjmp",
        "setlocale",
        "setvbuf",
        "signal",
        "sin",
        "sinf",
        "sinh",
        "sinhf",
        "snprintf",
        "sprintf",
        "sqrt",
        "sqrtf",
        "srand",
        "sscanf",
        "strcat",
        "strcat_s",
        "strchr",
        "strcmp",
        "strcoll",
        "strcpy",
        "strcpy_s",
        "strcspn",
        "strerror",
        "strerror_s",
        "strftime",
        "strlen",
        "strncat",
        "strncat_s",
        "strncmp",
        "strncpy",
        "strncpy_s",
        "strnlen",
        "strpbrk",
        "strrchr",
        "strspn",
        "strstr",
        "strtod",
        "strtof",
        "strtoimax",
        "strtok",
        "strtok_s",
        "strtol",
        "strtold",
        "strtoll",
        "strtoul",
        "strtoull",
        "strtoumax",
        "strxfrm",
        "swprintf",
        "system",
        "tan",
        "tanf",
        "tanh",
        "tanhf",
        "terminate",
        "tgamma",
        "tgammaf",
        "thrd_create",
        "thrd_current",
        "thrd_detach",
        "thrd_equal",
        "thrd_exit",
        "thrd_join",
        "thrd_yield",
        "time",
        "tmpfile",
        "tmpfile_s",
        "tmpnam",
        "tmpnam_s",
        "tolower",
        "toupper",
        "towlower",
        "towupper",
        "trunc",
        "truncf",
        "tss_create",
        "tss_delete",
        "tss_get",
        "tss_set",
        "unexpected",
        "ungetc",
        "ungetwc",
        "vfprintf",
        "vfwprintf",
        "vprintf",
        "vsnprintf",
        "vsprintf",
        "vswprintf",
        "vwprintf",
        "wcrtomb",
        "wcscat",
        "wcscat_s",
        "wcschr",
        "wcscmp",
        "wcscoll",
        "wcscpy",
        "wcscpy_s",
        "wcscspn",
        "wcsftime",
        "wcslen",
        "wcsncat",
        "wcsncat_s",
        "wcsncmp",
        "wcsncpy",
        "wcsncpy_s",
        "wcsnlen",
        "wcspbrk",
        "wcsrchr",
        "wcsrtombs",
        "wcsspn",
        "wcsstr",
        "wcstod",
        "wcstof",
        "wcstoimax",
        "wcstok",
        "wcstok_s",
        "wcstol",
        "wcstold",
        "wcstoll",
        "wcstombs",
        "wcstombs_s",
        "wcstoul",
        "wcstoull",
        "wcstoumax",
        "wcsxfrm",
        "wctomb",
        "wmemcpy_s",
        "wmemmove_s",
        "wprintf",
    };
    static_assert(std::is_sorted(std::begin(k_CrtSymbols), std::end(k_CrtSymbols)));
    return std::binary_search(std::begin(k_CrtSymbols), std::end(k_CrtSymbols), s);
}

auto IsDynamicCrtImport(std::string_view name, uint16_t machine) -> bool
{
    constexpr std::string_view k_ImpPrefix = "__imp_";
    if (!name.starts_with(k_ImpPrefix))
    {
        return false;
    }
    name.remove_prefix(k_ImpPrefix.size());
    if (MatchesCrtSymbol(name))
    {
        return true;
    }
    // I386 cdecl prefixes one extra leading `_` (`__imp__malloc`).
    if (machine == 0x014CU && name.starts_with('_'))
    {
        return MatchesCrtSymbol(name.substr(1));
    }
    return false;
}

// Scans one COFF archive member `[member_start, member_start + sz)` for an
// undefined external
// (`IMAGE_SYM_UNDEFINED`) symbol referencing a dynamic UCRT/vcruntime `__imp_`
// import. Skips `IMPORT_OBJECT_HEADER` import-library entries (`Machine == 0,
// Version == 0`) cleanly.
auto ScanCoffMemberDynamicCrt(std::istream& in, uint64_t memberStart, uint64_t sz, uint64_t fileSize, bool& malformed)
    -> bool
{
    if (sz < 20ULL || sz > fileSize - memberStart)
    {
        malformed = true;
        return false;
    }
    unsigned char hdr[56]{};
    if (!ReadExactAt(in, memberStart, hdr, 20U, fileSize))
    {
        malformed = true;
        return false;
    }
    const uint16_t k_Sig1 = ReadLe16(hdr + 0);
    const uint16_t k_Sig2 = ReadLe16(hdr + 2);
    bool bigobj = false;
    uint16_t machine = 0;
    uint32_t numSections = 0;
    uint32_t symOffset = 0;
    uint32_t numSymbols = 0;
    uint64_t headerAndSections = 0;
    if (k_Sig1 == 0U && k_Sig2 == 0xFFFFU)
    {
        const uint16_t k_Version = ReadLe16(hdr + 4);
        if (k_Version < 2U || sz < 56ULL)
        {
            // Short import header (`IMPORT_OBJECT_HEADER`, Version == 0) or
            // non-BigObj: skip.
            return false;
        }
        if (!ReadExactAt(in, memberStart + 20ULL, hdr + 20, 36U, fileSize))
        {
            malformed = true;
            return false;
        }
        static constexpr unsigned char k_BigobjClsid[16] = {0xC7, 0xA1, 0xBA, 0xD1, 0xEE, 0xBA, 0xA9, 0x4B,
                                                            0xAF, 0x20, 0xFA, 0xF6, 0x6A, 0xA4, 0xDC, 0xB8};
        if (!std::equal(std::begin(k_BigobjClsid), std::end(k_BigobjClsid), hdr + 12))
        {
            return false;
        }
        bigobj = true;
        machine = ReadLe16(hdr + 6);
        numSections = ReadLe32(hdr + 44);
        symOffset = ReadLe32(hdr + 48);
        numSymbols = ReadLe32(hdr + 52);
        headerAndSections = 56ULL + static_cast<uint64_t>(numSections) * 40ULL;
    }
    else
    {
        machine = k_Sig1;
        numSections = k_Sig2;
        symOffset = ReadLe32(hdr + 8);
        numSymbols = ReadLe32(hdr + 12);
        const uint16_t k_OptHeaderSize = ReadLe16(hdr + 16);
        headerAndSections = 20ULL + static_cast<uint64_t>(k_OptHeaderSize) + static_cast<uint64_t>(numSections) * 40ULL;
    }
    if (machine != 0x8664U /*AMD64*/ && machine != 0xAA64U /*ARM64*/ && machine != 0x014CU /*I386*/)
    {
        return false;
    }
    if (headerAndSections > sz)
    {
        malformed = true;
        return false;
    }
    if (symOffset == 0U || numSymbols == 0U)
    {
        return false;
    }
    const uint64_t k_SymStride = bigobj ? 20ULL : 18ULL;
    if (symOffset > sz || numSymbols > (sz - symOffset) / k_SymStride)
    {
        malformed = true;
        return false;
    }
    const uint64_t k_StrOffset = static_cast<uint64_t>(symOffset) + static_cast<uint64_t>(numSymbols) * k_SymStride;
    bool hasStrTable = false;
    uint32_t strSize = 0;
    if (k_StrOffset < sz)
    {
        if (k_StrOffset + 4ULL > sz)
        {
            malformed = true;
            return false;
        }
        unsigned char szBytes[4]{};
        if (!ReadExactAt(in, memberStart + k_StrOffset, szBytes, 4U, fileSize))
        {
            malformed = true;
            return false;
        }
        strSize = ReadLe32(szBytes);
        if (strSize < 4U || strSize > sz - k_StrOffset)
        {
            malformed = true;
            return false;
        }
        hasStrTable = true;
    }
    constexpr uint32_t k_MaxInmemStrtab = 16U << 20U;
    bool strLoaded = false;
    std::string strTable;
    std::string longBuf;
    const auto k_LookupStr = [&](uint32_t off, std::string_view& out) -> bool
    {
        if (!hasStrTable || off < 4U || off >= strSize)
        {
            malformed = true;
            return false;
        }
        if (strSize <= k_MaxInmemStrtab)
        {
            if (!strLoaded)
            {
                strTable.resize(strSize);
                if (!ReadExactAt(in, memberStart + k_StrOffset, strTable.data(), strSize, fileSize))
                {
                    malformed = true;
                    return false;
                }
                strLoaded = true;
            }
            const size_t k_Nul = strTable.find('\0', off);
            if (k_Nul == std::string::npos)
            {
                malformed = true;
                return false;
            }
            out = std::string_view(strTable).substr(off, k_Nul - off);
            return true;
        }
        const size_t k_Chunk = static_cast<size_t>(std::min<uint32_t>(256U, strSize - off));
        longBuf.resize(k_Chunk);
        if (!ReadExactAt(in, memberStart + k_StrOffset + off, longBuf.data(), k_Chunk, fileSize))
        {
            malformed = true;
            return false;
        }
        const size_t k_Nul = longBuf.find('\0');
        out = k_Nul == std::string::npos ? std::string_view{} : std::string_view(longBuf).substr(0, k_Nul);
        return true;
    };
    constexpr uint32_t k_BatchCap = 4096U;
    std::vector<unsigned char> symBuf(static_cast<size_t>(k_BatchCap) * static_cast<size_t>(k_SymStride));
    for (uint32_t i = 0; i < numSymbols;)
    {
        const uint32_t k_Count = std::min(k_BatchCap, numSymbols - i);
        const size_t k_BytesNeeded = static_cast<size_t>(k_Count) * static_cast<size_t>(k_SymStride);
        if (!ReadExactAt(in, memberStart + symOffset + static_cast<uint64_t>(i) * k_SymStride, symBuf.data(),
                         k_BytesNeeded, fileSize))
        {
            malformed = true;
            return false;
        }
        uint32_t j = 0;
        while (j < k_Count)
        {
            const unsigned char* rec = symBuf.data() + static_cast<size_t>(j) * static_cast<size_t>(k_SymStride);
            const uint32_t k_NZeros = ReadLe32(rec + 0);
            const uint32_t k_NStrOff = ReadLe32(rec + 4);
            const uint32_t k_Value = ReadLe32(rec + 8);
            const int32_t k_SecNum = bigobj ? static_cast<int32_t>(ReadLe32(rec + 12))
                                            : static_cast<int32_t>(static_cast<int16_t>(ReadLe16(rec + 12)));
            const uint8_t k_Sclass = bigobj ? rec[18] : rec[16];
            const uint8_t k_Naux = bigobj ? rec[19] : rec[17];
            const uint32_t k_Step = 1U + static_cast<uint32_t>(k_Naux);
            if (k_Step > numSymbols - (i + j))
            {
                malformed = true;
                return false;
            }
            // IMAGE_SYM_CLASS_EXTERNAL == 2; IMAGE_SYM_UNDEFINED (sec_num == 0 &&
            // value == 0).
            if (k_Sclass == 2U && k_SecNum == 0 && k_Value == 0U)
            {
                std::array<char, 8> shortBuf{};
                std::string_view symName;
                if (k_NZeros != 0U)
                {
                    std::memcpy(shortBuf.data(), rec, shortBuf.size());
                    const std::string_view k_ShortName(shortBuf.data(), shortBuf.size());
                    const size_t k_Nul = k_ShortName.find('\0');
                    symName = k_Nul == std::string_view::npos ? k_ShortName : k_ShortName.substr(0, k_Nul);
                }
                else if (!k_LookupStr(k_NStrOff, symName))
                {
                    return false;
                }
                if (IsDynamicCrtImport(symName, machine))
                {
                    return true;
                }
            }
            j += k_Step;
        }
        i += j;
    }
    return false;
}

// Walks a COFF `!<arch>\n` archive bounded by `file_size`, returning true if
// any COFF object member contains an undefined `__imp_` reference to a
// UCRT/vcruntime symbol. Any malformed header, size, offset or string table
// cleanly stops scanning without crashing.
auto ScanCoffArchiveDynamicCrt(std::istream& in, uint64_t fileSize) -> bool
{
    if (fileSize < 8ULL)
    {
        return false;
    }
    char magic[8]{};
    if (!ReadExactAt(in, 0ULL, magic, sizeof(magic), fileSize) || std::string_view(magic, sizeof(magic)) != "!<arch>\n")
    {
        return false;
    }
    uint64_t pos = 8ULL;
    while (pos < fileSize)
    {
        if (fileSize - pos < 60ULL)
        {
            return false;
        }
        char hdr[60]{};
        if (!ReadExactAt(in, pos, hdr, sizeof(hdr), fileSize) || hdr[58] != '`' || hdr[59] != '\n')
        {
            return false;
        }
        std::string_view name(hdr, 16);
        while (!name.empty() && name.back() == ' ')
        {
            name.remove_suffix(1);
        }
        std::string_view szText(hdr + 48, 10);
        while (!szText.empty() && szText.back() == ' ')
        {
            szText.remove_suffix(1);
        }
        while (!szText.empty() && szText.front() == ' ')
        {
            szText.remove_prefix(1);
        }
        if (szText.empty())
        {
            return false;
        }
        uint64_t sz = 0;
        const auto [k_Ptr, k_Ec] = std::from_chars(szText.data(), szText.data() + szText.size(), sz);
        if (k_Ec != std::errc{} || k_Ptr != szText.data() + szText.size())
        {
            return false;
        }
        pos += 60ULL;
        if (sz > fileSize - pos)
        {
            return false;
        }
        const uint64_t k_MemberStart = pos;
        pos += sz;
        if ((sz & 1ULL) != 0ULL && pos < fileSize)
        {
            ++pos;
        }
        if (name == "/" || name == "//" || name == "/<ECSYMBOLS>/" || name == "/SYM64/")
        {
            continue;
        }
        if (name.starts_with("#1/"))
        {
            return false;
        }
        bool malformed = false;
        if (ScanCoffMemberDynamicCrt(in, k_MemberStart, sz, fileSize, malformed))
        {
            return true;
        }
        if (malformed)
        {
            return false;
        }
    }
    return false;
}

} // namespace
} // namespace Agni::Project::Internal

namespace Agni::Project::Internal
{

// BLAKE3 of at most `limit` bytes; nullopt when unreadable or longer (it may
// grow while read). `dynamic_crt` (COFF): true when the bytes hold a
// `/DEFAULTLIB:msvcrt[d]` directive (built /MD, matched ASCII
// case-insensitively across read chunks) OR when a COFF `!<arch>\n` object
// member holds an undefined (`IMAGE_SYM_UNDEFINED`) reference to an `__imp_`
// UCRT/vcruntime symbol.
auto BoundedFileDigest(const std::filesystem::path& file, uintmax_t limit, bool* dynamicCrt)
    -> std::optional<std::string>
{
    std::ifstream in(file, std::ios::binary);
    if (!in)
    {
        return std::nullopt;
    }
    Hasher hasher;
    std::vector<char> buffer(size_t{1} << 16U);
    uintmax_t total = 0;
    std::string window; // the previous chunk's tail + this chunk, lower-cased
    constexpr size_t k_Carry = 32;
    while (in)
    {
        in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto k_Got = static_cast<size_t>(in.gcount());
        total += k_Got;
        if (total > limit)
        {
            return std::nullopt;
        }
        hasher.Update(buffer.data(), k_Got);
        if (dynamicCrt && !*dynamicCrt)
        {
            window.append(buffer.data(), k_Got);
            std::transform(window.begin(), window.end(), window.begin(),
                           [](char c)
                           {
                               return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
                           });
            *dynamicCrt = window.find("defaultlib:msvcrt") != std::string::npos ||
                          window.find("defaultlib:\"msvcrt") != std::string::npos;
            window.erase(0, window.size() > k_Carry ? window.size() - k_Carry : 0);
        }
    }
    if (in.bad())
    {
        return std::nullopt;
    }
    if (dynamicCrt && !*dynamicCrt)
    {
        in.clear();
        in.seekg(0, std::ios::beg);
        if (in)
        {
            *dynamicCrt = ScanCoffArchiveDynamicCrt(in, static_cast<uint64_t>(total));
        }
    }
    return hasher.GetHexDigest();
}

} // namespace Agni::Project::Internal
