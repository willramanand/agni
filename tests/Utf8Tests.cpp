#include "Utf8.h"

#include <array>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace
{
void Require(bool value, const char* message)
{
    if (!value)
    {
        std::fprintf(stderr, "UTF-8 test failed: %s\n", message);
        std::fflush(stderr);
        std::_Exit(1);
    }
}
auto ToBytes(std::string_view text) -> std::vector<unsigned char>
{
    std::vector<unsigned char> bytes(text.size());
    if (!bytes.empty())
    {
        std::memcpy(bytes.data(), text.data(), text.size());
    }
    return bytes;
}
// Lossy decode: well-formed scalars copied, one U+FFFD (EF BF BD) per maximal ill-formed
// subpart (the reference for std String.from_utf8_lossy).
auto LossyDecode(std::string_view text) -> std::string
{
    const auto k_Bytes = ToBytes(text);
    std::string out;
    for (size_t at = 0; at < text.size();)
    {
        const size_t k_Width = crux_utf8_decode(k_Bytes.data() + at, text.size() - at).width;
        if (k_Width != 0)
        {
            out.append(text.substr(at, k_Width));
            at += k_Width;
            continue;
        }
        const size_t k_Subpart = crux_utf8_maximal_subpart(k_Bytes.data() + at, text.size() - at);
        Require(k_Subpart >= 1, "an invalid sequence has a maximal subpart of at least 1 byte");
        out.append("\xef\xbf\xbd");
        at += k_Subpart;
    }
    return out;
}
void Run()
{
    Require(crux_utf8_validate(nullptr, 0).valid != 0, "empty text must be valid");
    Require(crux_utf8_decode(nullptr, 0).width == 0, "empty input has no next scalar");
    Require(crux_utf8_boundary(nullptr, 0, 0) != 0, "empty end is a boundary");
    Require(crux_utf8_boundary(nullptr, 0, 1) == 0, "past end is not a boundary");
    Require(crux_utf8_boundary(nullptr, 0, std::numeric_limits<size_t>::max()) == 0,
            "large out of range offsets must not access memory");
    size_t count = 0;
    for (uint32_t value = 0; value <= 0x10ffff; ++value)
    {
        std::array<unsigned char, 6> bytes{0xaa, 0xaa, 0xaa, 0xaa, 0xbb, 0xcc};
        const auto k_Original = bytes;
        const auto k_Width = crux_utf8_encode(value, bytes.data());
        if (value >= 0xd800 && value <= 0xdfff)
        {
            Require(k_Width == 0 && bytes == k_Original, "surrogates cannot encode or write output");
            continue;
        }
        Require(k_Width >= 1 && k_Width <= 4 && bytes[4] == 0xbb && bytes[5] == 0xcc,
                "encoding stays inside four bytes");
        const auto k_Decoded = crux_utf8_decode(bytes.data(), k_Width);
        Require(k_Decoded.width == k_Width && k_Decoded.value == value, "every scalar round-trips");
        const auto k_Validation = crux_utf8_validate(bytes.data(), k_Width);
        Require(k_Validation.valid && k_Validation.scalar_count == 1 && k_Validation.error_offset == k_Width,
                "encoded scalar must validate with exact byte and scalar counts");
        Require(crux_utf8_boundary(bytes.data(), k_Width, 0) && crux_utf8_boundary(bytes.data(), k_Width, k_Width),
                "scalar endpoints are boundaries");
        for (size_t inside = 1; inside < k_Width; ++inside)
        {
            Require(!crux_utf8_boundary(bytes.data(), k_Width, inside), "continuation byte is not a slicing boundary");
            Require(crux_utf8_decode(bytes.data(), inside).width == 0, "all truncated scalar prefixes are invalid");
        }
        ++count;
    }
    Require(count == 1112064, "all Unicode scalar values must be exercised");
    std::array<unsigned char, 4> untouched{0xaa, 0xaa, 0xaa, 0xaa};
    const auto k_Original = untouched;
    Require(crux_utf8_encode(0x110000, untouched.data()) == 0 && untouched == k_Original,
            "out of range scalar must not write");
    Require(crux_utf8_encode(UINT32_MAX, untouched.data()) == 0, "maximum integer is not a scalar");
    for (unsigned value = 0; value < 256; ++value)
    {
        const auto k_Byte = static_cast<unsigned char>(value);
        const auto k_Decoded = crux_utf8_decode(&k_Byte, 1);
        Require((k_Decoded.width != 0) == (value < 0x80), "single-byte validity is exact");
    }
    for (const auto k_Text : {std::string_view{"\xc0\x80", 2}, std::string_view{"\xc1\xbf", 2},
                              std::string_view{"\xe0\x9f\xbf", 3}, std::string_view{"\xed\xa0\x80", 3},
                              std::string_view{"\xed\xbf\xbf", 3}, std::string_view{"\xf0\x8f\xbf\xbf", 4},
                              std::string_view{"\xf4\x90\x80\x80", 4}, std::string_view{"\xf5\x80\x80\x80", 4},
                              std::string_view{"\xf8\x88\x80\x80\x80", 5}, std::string_view{"\xe2(\xa1", 3}})
    {
        const auto k_Bytes = ToBytes(k_Text);
        Require(crux_utf8_validate(k_Bytes.data(), k_Bytes.size()).valid == 0,
                "malformed/overlong/surrogate/out of range encodings must be rejected");
    }
    const std::string_view k_Text{"A\0\xc3\xa9\xf0\x9f\x98\x80\xef\xbb\xbf", 11};
    const auto k_Bytes = ToBytes(k_Text);
    const auto k_Validation = crux_utf8_validate(k_Bytes.data(), k_Bytes.size());
    Require(k_Validation.valid && k_Validation.scalar_count == 5 && k_Validation.error_offset == 11,
            "NUL, non-BMP and BOM are ordinary valid text scalars");
    // Unicode 3.9 worked example: 61 F1 80 80 E1 80 C2 62 80 63 80 BF 64 ->
    // a FFFD FFFD FFFD b FFFD c FFFD FFFD d (subparts F1 80 80 | E1 80 | C2 | 80 | 80 | BF).
    const std::string k_Lossy =
        LossyDecode(std::string_view{"\x61\xf1\x80\x80\xe1\x80\xc2\x62\x80\x63\x80\xbf\x64", 13});
    Require(k_Lossy == "a\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd"
                       "b\xef\xbf\xbd"
                       "c\xef\xbf\xbd\xef\xbf\xbd"
                       "d",
            "maximal subparts follow the Unicode 3.9 example");
    Require(crux_utf8_maximal_subpart(nullptr, 0) == 0, "empty input has no subpart");
}
auto Mix(uint64_t x) -> uint64_t
{
    x ^= x << 13U;
    x ^= x >> 7U;
    return x ^ (x << 17U);
}
// --lossy-hash N (R5.5b): the C++ side of test_std_string_lossy_differential. N seeded inputs
// (xorshift64, 0..23 bytes, 1/3 ASCII, 2/3 0x80..0xFF) through lossy_decode; every output byte
// and length folds into one hash that String.from_utf8_lossy must reproduce.
auto LossyHash(uint64_t inputs) -> uint64_t
{
    uint64_t state = 88172645463325252U;
    uint64_t hash = 1469598103934665603U;
    for (uint64_t q = 0; q < inputs; ++q)
    {
        char buffer[24] = {};
        state = Mix(state);
        const auto k_N = static_cast<size_t>(state % 24);
        for (size_t i = 0; i < k_N; ++i)
        {
            state = Mix(state);
            const uint64_t k_R = state;
            buffer[i] = static_cast<char>(k_R % 3 == 0 ? (k_R >> 8U) % 0x80U : 0x80U + (k_R >> 8U) % 0x80U);
        }
        const std::string k_Out = LossyDecode(std::string_view{buffer, k_N});
        for (const char k_Byte : k_Out)
        {
            hash = Mix(hash ^ static_cast<unsigned char>(k_Byte));
        }
        hash = Mix(hash ^ k_Out.size());
    }
    return hash;
}
} // namespace
// NOLINTNEXTLINE(misc-const-correctness) -- Standard C++ main signature requires char**.
auto main(int argc, char** argv) -> int
{
    if (argc == 3 && std::string_view{argv[1]} == "--lossy-hash")
    {
        uint64_t inputs = 0;
        const std::string_view k_Arg{argv[2]};
        const auto* const k_Begin = k_Arg.data();
        const auto* const k_End = k_Begin + k_Arg.size();
        const auto [k_Ptr, k_Ec] = std::from_chars(k_Begin, k_End, inputs);
        Require(k_Ec == std::errc{} && k_Ptr == k_End, "invalid --lossy-hash count");
        std::printf("%llu\n", static_cast<unsigned long long>(LossyHash(inputs)));
        return 0;
    }
    Run();
    std::puts("UTF-8 core tests passed; all 1,112,064 scalars round-tripped.");
    return 0;
}
