// UTF-8 fuzz harness (R2 phase end, docs/history.md#2026-11-21-r2-security): src/utf8.h, which
// validates every source file, decodes char literals and backs the std::string::utf8 oracle
// vectors, against an independent table check (Unicode Table 3-7, RFC 3629). Any input:
//   - agni_utf8_validate agrees with the table walk (valid, error_offset, scalar_count);
//   - every decoded scalar re-encodes to exactly its source bytes;
//   - agni_utf8_encode of any u32 either refuses it (surrogate / > 0x10FFFF) or decodes back.
// With AGNI_LIBFUZZER libFuzzer supplies main(); otherwise a replay main runs the corpus files
// given as arguments (ctest fuzz-replay-utf8).
#include "Utf8.h"
#include "platform/Files.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <system_error>
#include <vector>

namespace
{
[[noreturn]]
void Crash(const char* what)
{
    std::fprintf(stderr, "fuzz_utf8: %s\n", what);
#ifdef AGNI_LIBFUZZER
    std::abort();
#else
    std::fflush(stderr);
    std::_Exit(3);
#endif
}
// Width of the well-formed sequence at `bytes` per Table 3-7, or 0.
auto TableWidth(const unsigned char* bytes, size_t length) -> size_t
{
    const auto k_In = [&](size_t i, unsigned low, unsigned high)
    {
        return i < length && bytes[i] >= low && bytes[i] <= high;
    };
    const unsigned k_B = bytes[0];
    if (k_B <= 0x7f)
    {
        return 1;
    }
    if (k_B >= 0xc2 && k_B <= 0xdf)
    {
        return k_In(1, 0x80, 0xbf) ? 2 : 0;
    }
    if (k_B == 0xe0)
    {
        return k_In(1, 0xa0, 0xbf) && k_In(2, 0x80, 0xbf) ? 3 : 0;
    }
    if ((k_B >= 0xe1 && k_B <= 0xec) || k_B == 0xee || k_B == 0xef)
    {
        return k_In(1, 0x80, 0xbf) && k_In(2, 0x80, 0xbf) ? 3 : 0;
    }
    if (k_B == 0xed)
    {
        return k_In(1, 0x80, 0x9f) && k_In(2, 0x80, 0xbf) ? 3 : 0;
    }
    if (k_B == 0xf0)
    {
        return k_In(1, 0x90, 0xbf) && k_In(2, 0x80, 0xbf) && k_In(3, 0x80, 0xbf) ? 4 : 0;
    }
    if (k_B >= 0xf1 && k_B <= 0xf3)
    {
        return k_In(1, 0x80, 0xbf) && k_In(2, 0x80, 0xbf) && k_In(3, 0x80, 0xbf) ? 4 : 0;
    }
    if (k_B == 0xf4)
    {
        return k_In(1, 0x80, 0x8f) && k_In(2, 0x80, 0xbf) && k_In(3, 0x80, 0xbf) ? 4 : 0;
    }
    return 0;
}
void Check(const unsigned char* data, size_t size)
{
    size_t at = 0;
    size_t count = 0;
    while (at < size)
    {
        const size_t k_Width = TableWidth(data + at, size - at);
        const AgniUtf8Scalar k_Scalar = agni_utf8_decode(data + at, size - at);
        if (k_Scalar.width != k_Width)
        {
            Crash("agni_utf8_decode width disagrees with Table 3-7");
        }
        if (k_Width == 0)
        {
            break;
        }
        unsigned char encoded[4] = {};
        if (agni_utf8_encode(k_Scalar.value, encoded) != k_Width || std::memcmp(encoded, data + at, k_Width) != 0)
        {
            Crash("decoded scalar does not re-encode to its source bytes");
        }
        at += k_Width;
        ++count;
    }
    const AgniUtf8Validation k_Validation = agni_utf8_validate(data, size);
    if ((k_Validation.valid != 0) != (at == size) || k_Validation.error_offset != at ||
        k_Validation.scalar_count != count)
    {
        Crash("agni_utf8_validate disagrees with the table walk");
    }
    if (size >= 4)
    {
        uint32_t value = 0;
        std::memcpy(&value, data, 4);
        value &= 0x1fffffU; // reach the whole scalar range and just past it
        unsigned char encoded[4] = {};
        const size_t k_Width = agni_utf8_encode(value, encoded);
        const bool k_Scalar = value <= 0x10ffff && (value < 0xd800 || value > 0xdfff);
        if ((k_Width != 0) != k_Scalar)
        {
            Crash("agni_utf8_encode accepts a non-scalar or refuses a scalar");
        }
        if (k_Width != 0)
        {
            const AgniUtf8Scalar k_Back = agni_utf8_decode(encoded, k_Width);
            if (k_Back.width != k_Width || k_Back.value != value)
            {
                Crash("encoded scalar does not decode back");
            }
        }
    }
}
} // namespace

extern "C" auto LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) -> int
{
    Check(data, size);
    return 0;
}

#ifndef AGNI_LIBFUZZER
// NOLINTNEXTLINE(misc-const-correctness) -- Standard C++ main signature requires char**.
auto main(int argc, char** argv) -> int
{
    size_t files = 0;
    for (int i = 1; i < argc; ++i)
    {
        std::vector<std::filesystem::path> paths;
        std::error_code ec;
        if (std::filesystem::is_directory(argv[i], ec))
        {
            const std::filesystem::recursive_directory_iterator k_End;
            for (std::filesystem::recursive_directory_iterator it(argv[i], ec); !ec && it != k_End; it.increment(ec))
            {
                std::error_code fileEc;
                if (it->is_regular_file(fileEc))
                {
                    paths.push_back(it->path());
                }
            }
            if (ec)
            {
                std::fprintf(stderr, "fuzz_utf8: input %zu: %s\n", files + 1, ec.message().c_str());
                return 1;
            }
        }
        else if (ec)
        {
            std::fprintf(stderr, "fuzz_utf8: input %zu: %s\n", files + 1, ec.message().c_str());
            return 1;
        }
        else
        {
            paths.emplace_back(argv[i]);
        }
        for (const auto& path : paths)
        {
            const auto k_Text = Agni::TryReadWholeFile(path);
            if (!k_Text)
            {
                std::fprintf(stderr, "fuzz_utf8: input %zu failed to read %s: %s\n", files + 1, path.string().c_str(),
                             k_Text.error().c_str());
                return 1;
            }
            std::vector<unsigned char> bytes(k_Text->size());
            if (!bytes.empty())
            {
                std::memcpy(bytes.data(), k_Text->data(), k_Text->size());
            }
            Check(bytes.data(), bytes.size());
            ++files;
        }
    }
    std::printf("fuzz_utf8: %zu inputs ok\n", files);
    return files == 0 ? 1 : 0;
}
#endif
