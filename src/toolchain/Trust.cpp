#include "toolchain/Trust.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "protocol/Json.hpp"
#include "target/TargetSdkManifest.hpp"

namespace Agni::Toolchain
{
namespace
{

[[nodiscard]]
auto MakeTrustError(TrustErrorReason reason, std::string message) -> std::unexpected<TrustError>
{
    return std::unexpected(TrustError{reason, std::move(message)});
}

[[nodiscard]]
auto BytesToLowerHex(std::span<const uint8_t> bytes) -> std::string
{
    static constexpr std::array<char, 16> k_Hex = {'0', '1', '2', '3', '4', '5', '6', '7',
                                                   '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
    std::string out;
    out.reserve(bytes.size() * 2U);
    for (const uint8_t k_Byte : bytes)
    {
        out.push_back(k_Hex[static_cast<size_t>(k_Byte >> 4U)]);
        out.push_back(k_Hex[static_cast<size_t>(k_Byte & 0x0FU)]);
    }
    return out;
}

[[nodiscard]]
auto HexNibble(char ch) noexcept -> int
{
    if (ch >= '0' && ch <= '9')
    {
        return ch - '0';
    }
    if (ch >= 'a' && ch <= 'f')
    {
        return 10 + (ch - 'a');
    }
    return -1;
}

// ============================================================================
// FIPS 180-4 SHA-256
// ============================================================================

[[nodiscard]]
constexpr auto Rotr32(uint32_t x, unsigned n) noexcept -> uint32_t
{
    return (x >> n) | (x << (32U - n));
}

constexpr std::array<uint32_t, 64> k_Sha256K = {
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
    0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
    0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
    0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
    0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
    0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
    0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
    0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U};

void Sha256Compress(std::array<uint32_t, 8>& state, const uint8_t block[64]) noexcept
{
    std::array<uint32_t, 64> w{};
    for (size_t i = 0; i < 16U; ++i)
    {
        w[i] = (static_cast<uint32_t>(block[i * 4U]) << 24U) | (static_cast<uint32_t>(block[i * 4U + 1U]) << 16U) |
               (static_cast<uint32_t>(block[i * 4U + 2U]) << 8U) | static_cast<uint32_t>(block[i * 4U + 3U]);
    }
    for (size_t i = 16U; i < 64U; ++i)
    {
        const uint32_t k_S0 = Rotr32(w[i - 15U], 7U) ^ Rotr32(w[i - 15U], 18U) ^ (w[i - 15U] >> 3U);
        const uint32_t k_S1 = Rotr32(w[i - 2U], 17U) ^ Rotr32(w[i - 2U], 19U) ^ (w[i - 2U] >> 10U);
        w[i] = w[i - 16U] + k_S0 + w[i - 7U] + k_S1;
    }

    uint32_t a = state[0];
    uint32_t b = state[1];
    uint32_t c = state[2];
    uint32_t d = state[3];
    uint32_t e = state[4];
    uint32_t f = state[5];
    uint32_t g = state[6];
    uint32_t h = state[7];

    for (size_t i = 0; i < 64U; ++i)
    {
        const uint32_t k_S1 = Rotr32(e, 6U) ^ Rotr32(e, 11U) ^ Rotr32(e, 25U);
        const uint32_t k_Ch = (e & f) ^ ((~e) & g);
        const uint32_t k_Temp1 = h + k_S1 + k_Ch + k_Sha256K[i] + w[i];
        const uint32_t k_S0 = Rotr32(a, 2U) ^ Rotr32(a, 13U) ^ Rotr32(a, 22U);
        const uint32_t k_Maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t k_Temp2 = k_S0 + k_Maj;

        h = g;
        g = f;
        f = e;
        e = d + k_Temp1;
        d = c;
        c = b;
        b = a;
        a = k_Temp1 + k_Temp2;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

// ============================================================================
// FIPS 180-4 SHA-512
// ============================================================================

[[nodiscard]]
constexpr auto Rotr64(uint64_t x, unsigned n) noexcept -> uint64_t
{
    return (x >> n) | (x << (64U - n));
}

constexpr std::array<uint64_t, 80> k_Sha512K = {
    0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL, 0x3956c25bf348b538ULL,
    0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL, 0xd807aa98a3030242ULL, 0x12835b0145706fbeULL,
    0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL, 0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL,
    0xc19bf174cf692694ULL, 0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL, 0x983e5152ee66dfabULL,
    0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL, 0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL,
    0x06ca6351e003826fULL, 0x142929670a0e6e70ULL, 0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL,
    0x53380d139d95b3dfULL, 0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL, 0xd192e819d6ef5218ULL,
    0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL, 0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL,
    0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL, 0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL,
    0x682e6ff3d6b2b8a3ULL, 0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL, 0xca273eceea26619cULL,
    0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL, 0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL,
    0x113f9804bef90daeULL, 0x1b710b35131c471bULL, 0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL,
    0x431d67c49c100d4cULL, 0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL};

void Sha512Compress(std::array<uint64_t, 8>& state, const uint8_t block[128]) noexcept
{
    std::array<uint64_t, 80> w{};
    for (size_t i = 0; i < 16U; ++i)
    {
        uint64_t val = 0;
        for (size_t j = 0; j < 8U; ++j)
        {
            val = (val << 8U) | static_cast<uint64_t>(block[i * 8U + j]);
        }
        w[i] = val;
    }
    for (size_t i = 16U; i < 80U; ++i)
    {
        const uint64_t k_S0 = Rotr64(w[i - 15U], 1U) ^ Rotr64(w[i - 15U], 8U) ^ (w[i - 15U] >> 7U);
        const uint64_t k_S1 = Rotr64(w[i - 2U], 19U) ^ Rotr64(w[i - 2U], 61U) ^ (w[i - 2U] >> 6U);
        w[i] = w[i - 16U] + k_S0 + w[i - 7U] + k_S1;
    }

    uint64_t a = state[0];
    uint64_t b = state[1];
    uint64_t c = state[2];
    uint64_t d = state[3];
    uint64_t e = state[4];
    uint64_t f = state[5];
    uint64_t g = state[6];
    uint64_t h = state[7];

    for (size_t i = 0; i < 80U; ++i)
    {
        const uint64_t k_S1 = Rotr64(e, 14U) ^ Rotr64(e, 18U) ^ Rotr64(e, 41U);
        const uint64_t k_Ch = (e & f) ^ ((~e) & g);
        const uint64_t k_Temp1 = h + k_S1 + k_Ch + k_Sha512K[i] + w[i];
        const uint64_t k_S0 = Rotr64(a, 28U) ^ Rotr64(a, 34U) ^ Rotr64(a, 39U);
        const uint64_t k_Maj = (a & b) ^ (a & c) ^ (b & c);
        const uint64_t k_Temp2 = k_S0 + k_Maj;

        h = g;
        g = f;
        f = e;
        e = d + k_Temp1;
        d = c;
        c = b;
        b = a;
        a = k_Temp1 + k_Temp2;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

class Sha512Stream
{
public:
    void Update(std::span<const uint8_t> data) noexcept
    {
        size_t pos = 0;
        while (pos < data.size())
        {
            const size_t k_Take = std::min<size_t>(128U - m_BufLen, data.size() - pos);
            std::copy_n(data.begin() + static_cast<ptrdiff_t>(pos), k_Take,
                        m_Buf.begin() + static_cast<ptrdiff_t>(m_BufLen));
            m_BufLen += k_Take;
            pos += k_Take;
            m_TotalBytes += k_Take;
            if (m_BufLen == 128U)
            {
                Sha512Compress(m_State, m_Buf.data());
                m_BufLen = 0;
            }
        }
    }

    [[nodiscard]]
    auto Finalize() noexcept -> std::array<uint8_t, 64>
    {
        const uint64_t k_BitsLow = m_TotalBytes << 3U;
        const uint64_t k_BitsHigh = m_TotalBytes >> 61U;
        m_Buf[m_BufLen++] = 0x80U;
        if (m_BufLen > 112U)
        {
            std::fill(m_Buf.begin() + static_cast<ptrdiff_t>(m_BufLen), m_Buf.end(), uint8_t{0});
            Sha512Compress(m_State, m_Buf.data());
            m_BufLen = 0;
        }
        std::fill(m_Buf.begin() + static_cast<ptrdiff_t>(m_BufLen), m_Buf.begin() + 112, uint8_t{0});
        for (size_t i = 0; i < 8U; ++i)
        {
            m_Buf[112U + i] = static_cast<uint8_t>((k_BitsHigh >> (56U - i * 8U)) & 0xFFU);
            m_Buf[120U + i] = static_cast<uint8_t>((k_BitsLow >> (56U - i * 8U)) & 0xFFU);
        }
        Sha512Compress(m_State, m_Buf.data());

        std::array<uint8_t, 64> digest{};
        for (size_t i = 0; i < 8U; ++i)
        {
            for (size_t j = 0; j < 8U; ++j)
            {
                digest[i * 8U + j] = static_cast<uint8_t>((m_State[i] >> (56U - j * 8U)) & 0xFFU);
            }
        }
        return digest;
    }

private:
    std::array<uint64_t, 8> m_State = {0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL,
                                       0xa54ff53a5f1d36f1ULL, 0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL,
                                       0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL};
    std::array<uint8_t, 128> m_Buf{};
    size_t m_BufLen = 0;
    uint64_t m_TotalBytes = 0;
};

// ============================================================================
// Pure-C++ RFC 8032 Ed25519 Verification (16-limb radix 2^16, portable int64_t)
// ============================================================================

using Gf = std::array<int64_t, 16>;

constexpr Gf k_Gf0 = {};
constexpr Gf k_Gf1 = {1};
constexpr Gf k_Ed25519D = {0x78a3, 0x1359, 0x4dca, 0x75eb, 0xd8ab, 0x4141, 0x0a4d, 0x0070,
                           0xe898, 0x7779, 0x4079, 0x8cc7, 0xfe73, 0x2b6f, 0x6cee, 0x5203};
constexpr Gf k_Ed25519I = {0xa0b0, 0x4a0e, 0x1b27, 0xc4ee, 0xe478, 0xad2f, 0x1806, 0x2f43,
                           0xd7a7, 0x3dfb, 0x0099, 0x2b4d, 0xdf0b, 0x4fc1, 0x2480, 0x2b83};
constexpr Gf k_Ed25519Bx = {0xd51a, 0x8f25, 0x2d60, 0xc956, 0xa7b2, 0x9525, 0xc760, 0x692c,
                            0xdc5c, 0xfdd6, 0xe231, 0xc0a4, 0x53fe, 0xcd6e, 0x36d3, 0x2169};
constexpr Gf k_Ed25519By = {0x6658, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666,
                            0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666};

// Group order L (little-endian bytes) for canonical scalar checking and reduction.
constexpr std::array<uint8_t, 32> k_Ed25519Order = {0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7,
                                                    0xa2, 0xde, 0xf9, 0xde, 0x14, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                                    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10};

// Field prime p = 2^255 - 19 (little-endian bytes) for strict non-canonical encoding checks.
constexpr std::array<uint8_t, 32> k_Ed25519Prime = {0xed, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                                    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                                    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x7f};

[[nodiscard]]
auto IsLessLe(std::span<const uint8_t, 32> a, std::span<const uint8_t, 32> b) noexcept -> bool
{
    for (size_t i = 32U; i-- > 0;)
    {
        if (a[i] != b[i])
        {
            return a[i] < b[i];
        }
    }
    return false;
}

[[nodiscard]]
constexpr auto Sar64(int64_t v, unsigned shift) noexcept -> int64_t
{
    if (shift == 0U)
    {
        return v;
    }
    const uint64_t k_U = static_cast<uint64_t>(v);
    const uint64_t k_Mask = (v < 0) ? (~uint64_t{0} << (64U - shift)) : uint64_t{0};
    return static_cast<int64_t>((k_U >> shift) | k_Mask);
}

[[nodiscard]]
constexpr auto Shl64(int64_t v, unsigned shift) noexcept -> int64_t
{
    return static_cast<int64_t>(static_cast<uint64_t>(v) << shift);
}

[[nodiscard]]
constexpr auto BitAnd64(int64_t a, uint64_t b) noexcept -> int64_t
{
    return static_cast<int64_t>(static_cast<uint64_t>(a) & b);
}

void Car25519(Gf& o) noexcept
{
    for (size_t i = 0; i < 16U; ++i)
    {
        o[i] += static_cast<int64_t>(uint64_t{1} << 16U);
        const int64_t k_Carry = Sar64(o[i], 16U);
        o[(i + 1U) % 16U] += k_Carry - 1 + (i == 15U ? 37 * (k_Carry - 1) : 0);
        o[i] -= Shl64(k_Carry, 16U);
    }
}

void Sel25519(Gf& p, Gf& q, int b) noexcept
{
    const uint64_t k_Mask = ~static_cast<uint64_t>(static_cast<int64_t>(b) - 1);
    for (size_t i = 0; i < 16U; ++i)
    {
        const uint64_t k_P = static_cast<uint64_t>(p[i]);
        const uint64_t k_Q = static_cast<uint64_t>(q[i]);
        const uint64_t k_T = k_Mask & (k_P ^ k_Q);
        p[i] = static_cast<int64_t>(k_P ^ k_T);
        q[i] = static_cast<int64_t>(k_Q ^ k_T);
    }
}

auto Pack25519(const Gf& n) noexcept -> std::array<uint8_t, 32>
{
    Gf t = n;
    Car25519(t);
    Car25519(t);
    Car25519(t);
    Gf m{};
    for (int j = 0; j < 2; ++j)
    {
        m[0] = t[0] - 0xffed;
        for (size_t i = 1U; i < 15U; ++i)
        {
            m[i] = t[i] - 0xffff - static_cast<int64_t>(static_cast<uint64_t>(Sar64(m[i - 1U], 16U)) & 1U);
            m[i - 1U] = BitAnd64(m[i - 1U], 0xffffU);
        }
        m[15] = t[15] - 0x7fff - static_cast<int64_t>(static_cast<uint64_t>(Sar64(m[14], 16U)) & 1U);
        const int k_Borrow = static_cast<int>(static_cast<uint64_t>(Sar64(m[15], 16U)) & 1U);
        m[14] = BitAnd64(m[14], 0xffffU);
        Sel25519(t, m, 1 - k_Borrow);
    }
    std::array<uint8_t, 32> out{};
    for (size_t i = 0; i < 16U; ++i)
    {
        out[2U * i] = static_cast<uint8_t>(static_cast<uint64_t>(t[i]) & 0xffU);
        out[2U * i + 1U] = static_cast<uint8_t>(Sar64(t[i], 8U));
    }
    return out;
}

auto Unpack25519(const std::array<uint8_t, 32>& n) noexcept -> Gf
{
    Gf o{};
    for (size_t i = 0; i < 16U; ++i)
    {
        o[i] = static_cast<int64_t>(n[2U * i]) + static_cast<int64_t>(static_cast<uint64_t>(n[2U * i + 1U]) << 8U);
    }
    o[15] = BitAnd64(o[15], 0x7fffU);
    return o;
}

auto GfAdd(const Gf& a, const Gf& b) noexcept -> Gf
{
    Gf o{};
    for (size_t i = 0; i < 16U; ++i)
    {
        o[i] = a[i] + b[i];
    }
    return o;
}

auto GfSub(const Gf& a, const Gf& b) noexcept -> Gf
{
    Gf o{};
    for (size_t i = 0; i < 16U; ++i)
    {
        o[i] = a[i] - b[i];
    }
    return o;
}

auto GfMul(const Gf& a, const Gf& b) noexcept -> Gf
{
    std::array<int64_t, 31> t{};
    for (size_t i = 0; i < 16U; ++i)
    {
        for (size_t j = 0; j < 16U; ++j)
        {
            t[i + j] += a[i] * b[j];
        }
    }
    for (size_t i = 0; i < 15U; ++i)
    {
        t[i] += 38 * t[i + 16U];
    }
    Gf o{};
    for (size_t i = 0; i < 16U; ++i)
    {
        o[i] = t[i];
    }
    Car25519(o);
    Car25519(o);
    return o;
}

auto GfSq(const Gf& a) noexcept -> Gf
{
    return GfMul(a, a);
}

auto GfEq(const Gf& a, const Gf& b) noexcept -> bool
{
    const auto k_Pa = Pack25519(a);
    const auto k_Pb = Pack25519(b);
    uint8_t diff = 0;
    for (size_t i = 0; i < 32U; ++i)
    {
        diff |= static_cast<uint8_t>(k_Pa[i] ^ k_Pb[i]);
    }
    return diff == 0U;
}

auto Pow2523(const Gf& i) noexcept -> Gf
{
    Gf c = i;
    for (int a = 250; a >= 0; --a)
    {
        c = GfSq(c);
        if (a != 1)
        {
            c = GfMul(c, i);
        }
    }
    return c;
}

struct EdPoint
{
    Gf m_X{};
    Gf m_Y{};
    Gf m_Z{};
    Gf m_T{};
};

void EdCswap(EdPoint& p, EdPoint& q, int b) noexcept
{
    Sel25519(p.m_X, q.m_X, b);
    Sel25519(p.m_Y, q.m_Y, b);
    Sel25519(p.m_Z, q.m_Z, b);
    Sel25519(p.m_T, q.m_T, b);
}

auto EdAdd(const EdPoint& p, const EdPoint& q) noexcept -> EdPoint
{
    const Gf k_A = GfMul(GfSub(p.m_Y, p.m_X), GfSub(q.m_Y, q.m_X));
    const Gf k_B = GfMul(GfAdd(p.m_Y, p.m_X), GfAdd(q.m_Y, q.m_X));
    const Gf k_C = GfMul(GfMul(p.m_T, q.m_T), GfAdd(k_Ed25519D, k_Ed25519D));
    const Gf k_D = GfMul(GfAdd(p.m_Z, p.m_Z), q.m_Z);
    const Gf k_E = GfSub(k_B, k_A);
    const Gf k_F = GfSub(k_D, k_C);
    const Gf k_G = GfAdd(k_D, k_C);
    const Gf k_H = GfAdd(k_B, k_A);
    return EdPoint{GfMul(k_E, k_F), GfMul(k_G, k_H), GfMul(k_F, k_G), GfMul(k_E, k_H)};
}

auto EdScalarMult(const EdPoint& q, const std::array<uint8_t, 32>& scalar) noexcept -> EdPoint
{
    EdPoint p{k_Gf0, k_Gf1, k_Gf1, k_Gf0};
    EdPoint base = q;
    for (int i = 255; i >= 0; --i)
    {
        const auto k_Idx = static_cast<unsigned>(i);
        const int k_Bit = static_cast<int>((static_cast<unsigned>(scalar[k_Idx >> 3U]) >> (k_Idx & 7U)) & 1U);
        EdCswap(p, base, k_Bit);
        base = EdAdd(base, p);
        p = EdAdd(p, p);
        EdCswap(p, base, k_Bit);
    }
    return p;
}

auto EdUnpackPoint(const std::array<uint8_t, 32>& encoded) noexcept -> std::optional<EdPoint>
{
    // Strict RFC 8032 canonical y check: y < 2^255 - 19.
    std::array<uint8_t, 32> yBytes = encoded;
    const uint8_t k_SignBit = static_cast<uint8_t>(encoded[31] >> 7U);
    yBytes[31] &= 0x7FU;
    if (!IsLessLe(yBytes, k_Ed25519Prime))
    {
        return std::nullopt;
    }

    const Gf k_Y = Unpack25519(encoded);
    const Gf k_Y2 = GfSq(k_Y);
    const Gf k_Num = GfSub(k_Y2, k_Gf1);
    const Gf k_Den = GfAdd(GfMul(k_Y2, k_Ed25519D), k_Gf1);
    const Gf k_Den2 = GfSq(k_Den);
    const Gf k_Den4 = GfSq(k_Den2);
    const Gf k_Den7 = GfMul(GfMul(k_Den4, k_Den2), k_Den);
    Gf x = GfMul(GfMul(k_Num, GfMul(k_Den2, k_Den)), Pow2523(GfMul(k_Num, k_Den7)));
    const Gf k_Check = GfMul(GfSq(x), k_Den);
    if (!GfEq(k_Check, k_Num))
    {
        if (!GfEq(k_Check, GfSub(k_Gf0, k_Num)))
        {
            return std::nullopt;
        }
        x = GfMul(x, k_Ed25519I);
    }
    const auto k_Px = Pack25519(x);
    if (k_Px[0] == 0U && std::all_of(k_Px.begin(), k_Px.end(),
                                     [](uint8_t b)
                                     {
                                         return b == 0U;
                                     }))
    {
        if (k_SignBit != 0U)
        {
            // Non-canonical negative zero encoding rejected per RFC 8032 §5.1.3.
            return std::nullopt;
        }
    }
    else if ((k_Px[0] & 1U) != k_SignBit)
    {
        x = GfSub(k_Gf0, x);
    }
    return EdPoint{x, k_Y, k_Gf1, GfMul(x, k_Y)};
}

auto EdPointsEqual(const EdPoint& a, const EdPoint& b) noexcept -> bool
{
    return GfEq(GfMul(a.m_X, b.m_Z), GfMul(b.m_X, a.m_Z)) && GfEq(GfMul(a.m_Y, b.m_Z), GfMul(b.m_Y, a.m_Z));
}

auto ReduceModL(const std::array<uint8_t, 64>& hash) noexcept -> std::array<uint8_t, 32>
{
    std::array<int64_t, 64> x{};
    for (size_t i = 0; i < 64U; ++i)
    {
        x[i] = static_cast<int64_t>(hash[i]);
    }
    for (size_t i = 63U; i >= 32U; --i)
    {
        int64_t carry = 0;
        for (size_t j = i - 32U; j < i - 12U; ++j)
        {
            x[j] += carry - 16 * x[i] * static_cast<int64_t>(k_Ed25519Order[j - (i - 32U)]);
            carry = Sar64(x[j] + 128, 8U);
            x[j] -= carry * 256;
        }
        x[i - 12U] += carry;
        x[i] = 0;
    }
    int64_t carry = 0;
    for (size_t j = 0; j < 32U; ++j)
    {
        x[j] += carry - Sar64(x[31], 4U) * static_cast<int64_t>(k_Ed25519Order[j]);
        carry = Sar64(x[j], 8U);
        x[j] = BitAnd64(x[j], 255U);
    }
    for (size_t j = 0; j < 32U; ++j)
    {
        x[j] -= carry * static_cast<int64_t>(k_Ed25519Order[j]);
    }
    std::array<uint8_t, 32> out{};
    for (size_t i = 0; i < 32U; ++i)
    {
        if (i + 1U < 32U)
        {
            x[i + 1U] += Sar64(x[i], 8U);
        }
        out[i] = static_cast<uint8_t>(static_cast<uint64_t>(x[i]) & 0xFFU);
    }
    return out;
}

// ============================================================================
// Canonical JSON Serialization & Strict Parsing Helpers
// ============================================================================

void AppendCanonicalJsonString(std::string& out, std::string_view value)
{
    static constexpr std::array<char, 16> k_Hex = {'0', '1', '2', '3', '4', '5', '6', '7',
                                                   '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
    out.push_back('"');
    for (const char k_Ch : value)
    {
        const auto k_Byte = static_cast<uint8_t>(k_Ch);
        switch (k_Byte)
        {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\b':
            out += "\\b";
            break;
        case '\f':
            out += "\\f";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (k_Byte < 0x20U)
            {
                out += "\\u00";
                out.push_back(k_Hex[static_cast<size_t>(k_Byte >> 4U)]);
                out.push_back(k_Hex[static_cast<size_t>(k_Byte & 0x0FU)]);
            }
            else
            {
                out.push_back(k_Ch);
            }
            break;
        }
    }
    out.push_back('"');
}

void DumpCanonicalJson(const Protocol::Json& node, std::string& out)
{
    switch (node.GetKind())
    {
    case Protocol::Json::Kind::Null:
        out += "null";
        break;
    case Protocol::Json::Kind::Boolean:
        out += node.AsBoolean() ? "true" : "false";
        break;
    case Protocol::Json::Kind::Number:
        out += node.Text();
        break;
    case Protocol::Json::Kind::String:
        AppendCanonicalJsonString(out, node.Text());
        break;
    case Protocol::Json::Kind::Array:
        out.push_back('[');
        for (size_t i = 0; i < node.Items().size(); ++i)
        {
            if (i != 0U)
            {
                out.push_back(',');
            }
            DumpCanonicalJson(node.Items()[i], out);
        }
        out.push_back(']');
        break;
    case Protocol::Json::Kind::Object:
    {
        std::vector<const std::pair<std::string, Protocol::Json>*> sorted;
        sorted.reserve(node.Members().size());
        for (const auto& member : node.Members())
        {
            sorted.push_back(&member);
        }
        std::sort(sorted.begin(), sorted.end(),
                  [](const auto* lhs, const auto* rhs)
                  {
                      return lhs->first < rhs->first;
                  });
        out.push_back('{');
        for (size_t i = 0; i < sorted.size(); ++i)
        {
            if (i != 0U)
            {
                out.push_back(',');
            }
            AppendCanonicalJsonString(out, sorted[i]->first);
            out.push_back(':');
            DumpCanonicalJson(sorted[i]->second, out);
        }
        out.push_back('}');
        break;
    }
    }
}

[[nodiscard]]
auto CheckNoDuplicateKeys(const Protocol::Json& node, std::string_view path) -> std::expected<void, TrustError>
{
    if (node.IsObject())
    {
        std::set<std::string, std::less<>> seen;
        for (const auto& [k_Key, k_Val] : node.Members())
        {
            if (!seen.insert(k_Key).second)
            {
                return MakeTrustError(TrustErrorReason::DuplicateKey,
                                      "duplicate JSON key '" + k_Key + "' at '" + std::string(path) + "'");
            }
            if (const auto k_Ok = CheckNoDuplicateKeys(k_Val, std::string(path) + "." + k_Key); !k_Ok)
            {
                return k_Ok;
            }
        }
    }
    else if (node.IsArray())
    {
        for (size_t i = 0; i < node.Items().size(); ++i)
        {
            if (const auto k_Ok =
                    CheckNoDuplicateKeys(node.Items()[i], std::string(path) + "[" + std::to_string(i) + "]");
                !k_Ok)
            {
                return k_Ok;
            }
        }
    }
    return {};
}

[[nodiscard]]
auto ParseStrictJson(std::string_view text) -> std::expected<Protocol::Json, TrustError>
{
    auto outcome = Protocol::TryParseJson(text);
    if (!outcome.m_Value)
    {
        return MakeTrustError(TrustErrorReason::InvalidJson, std::move(outcome.m_Error));
    }
    if (const auto k_Ok = CheckNoDuplicateKeys(*outcome.m_Value, "$"); !k_Ok)
    {
        return std::unexpected(k_Ok.error());
    }
    return std::move(*outcome.m_Value);
}

[[nodiscard]]
auto RequireString(const Protocol::Json& obj, std::string_view key, std::string_view ctx)
    -> std::expected<std::string, TrustError>
{
    const auto* val = obj.StringAt(key);
    if (val == nullptr || val->empty())
    {
        return MakeTrustError(TrustErrorReason::InvalidJson,
                              std::string(ctx) + " missing required non-empty string '" + std::string(key) + "'");
    }
    return *val;
}

[[nodiscard]]
auto RequirePositiveInt(const Protocol::Json& obj, std::string_view key, std::string_view ctx)
    -> std::expected<uint64_t, TrustError>
{
    const auto k_Val = obj.IntegerAt(key);
    if (!k_Val || *k_Val <= 0)
    {
        return MakeTrustError(TrustErrorReason::InvalidJson,
                              std::string(ctx) + " missing required positive integer '" + std::string(key) + "'");
    }
    return static_cast<uint64_t>(*k_Val);
}

[[nodiscard]]
auto ParseDigitRange(std::string_view s, size_t pos, size_t count) -> std::optional<int>
{
    if (pos + count > s.size())
    {
        return std::nullopt;
    }
    int val = 0;
    for (size_t i = 0; i < count; ++i)
    {
        const char k_Ch = s[pos + i];
        if (k_Ch < '0' || k_Ch > '9')
        {
            return std::nullopt;
        }
        val = val * 10 + (k_Ch - '0');
    }
    return val;
}

[[nodiscard]]
auto IsLeapYear(int year) noexcept -> bool
{
    return (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
}

[[nodiscard]]
auto DaysInMonth(int year, int month) noexcept -> int
{
    static constexpr std::array<int, 12> k_Days = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month == 2 && IsLeapYear(year))
    {
        return 29;
    }
    return k_Days[static_cast<size_t>(month - 1)];
}

// Howard Hinnant civil-from-days formula (UTC, exact across Gregorian calendar).
[[nodiscard]]
auto DaysFromCivil(int y, unsigned m, unsigned d) noexcept -> int64_t
{
    y -= m <= 2U ? 1 : 0;
    const int k_Era = (y >= 0 ? y : y - 399) / 400;
    const unsigned k_Yoe = static_cast<unsigned>(y - k_Era * 400);
    const unsigned k_Doy = (153U * (m + (m > 2U ? static_cast<unsigned>(-3) : 9U)) + 2U) / 5U + d - 1U;
    const unsigned k_Doe = k_Yoe * 365U + k_Yoe / 4U - k_Yoe / 100U + k_Doy;
    return static_cast<int64_t>(k_Era) * 146097 + static_cast<int64_t>(k_Doe) - 719468;
}

[[nodiscard]]
auto ParseRolePolicy(const Protocol::Json& rolesObj, std::string_view roleName,
                     const std::map<std::string, TrustKey, std::less<>>& keys) -> std::expected<RolePolicy, TrustError>
{
    const auto* roleObj = rolesObj.Get(roleName);
    if (roleObj == nullptr || !roleObj->IsObject())
    {
        return MakeTrustError(TrustErrorReason::InvalidJson,
                              "root metadata missing role '" + std::string(roleName) + "'");
    }
    const auto k_Threshold = RequirePositiveInt(*roleObj, "threshold", roleName);
    if (!k_Threshold)
    {
        return std::unexpected(k_Threshold.error());
    }
    const auto* keyIdsArr = roleObj->Get("keyids");
    if (keyIdsArr == nullptr || !keyIdsArr->IsArray() || keyIdsArr->Items().empty())
    {
        return MakeTrustError(TrustErrorReason::InvalidKey,
                              "role '" + std::string(roleName) + "' must list non-empty keyids");
    }
    RolePolicy policy;
    std::set<std::string, std::less<>> seen;
    for (const auto& item : keyIdsArr->Items())
    {
        if (!item.IsString() || item.Text().empty())
        {
            return MakeTrustError(TrustErrorReason::InvalidKey, "role keyid must be a non-empty string");
        }
        if (!seen.insert(item.Text()).second)
        {
            return MakeTrustError(TrustErrorReason::InvalidKey,
                                  "duplicate keyid '" + item.Text() + "' in role '" + std::string(roleName) + "'");
        }
        if (!keys.contains(item.Text()))
        {
            return MakeTrustError(TrustErrorReason::InvalidKey, "role '" + std::string(roleName) +
                                                                    "' references unknown keyid '" + item.Text() + "'");
        }
        policy.m_KeyIds.push_back(item.Text());
    }
    if (*k_Threshold > static_cast<uint64_t>(policy.m_KeyIds.size()))
    {
        return MakeTrustError(TrustErrorReason::ThresholdNotMet,
                              "role '" + std::string(roleName) + "' threshold exceeds assigned key count");
    }
    policy.m_Threshold = static_cast<uint32_t>(*k_Threshold);
    return policy;
}

[[nodiscard]]
auto ParseSignatures(const Protocol::Json& envelope) -> std::expected<std::vector<TrustSignature>, TrustError>
{
    const auto* sigsArr = envelope.Get("signatures");
    if (sigsArr == nullptr || !sigsArr->IsArray() || sigsArr->Items().empty())
    {
        return MakeTrustError(TrustErrorReason::InvalidSignature, "metadata missing non-empty signatures array");
    }
    std::vector<TrustSignature> out;
    out.reserve(sigsArr->Items().size());
    for (const auto& item : sigsArr->Items())
    {
        if (!item.IsObject())
        {
            return MakeTrustError(TrustErrorReason::InvalidSignature, "signature entry must be an object");
        }
        const auto k_KeyId = RequireString(item, "keyid", "signature");
        const auto k_SigHex = RequireString(item, "sig", "signature");
        if (!k_KeyId)
        {
            return std::unexpected(k_KeyId.error());
        }
        if (!k_SigHex)
        {
            return std::unexpected(k_SigHex.error());
        }
        TrustSignature sig;
        sig.m_KeyId = *k_KeyId;
        if (!DecodeLowerHex(*k_SigHex, sig.m_Signature))
        {
            return MakeTrustError(TrustErrorReason::InvalidSignature,
                                  "signature hex must be 128 lowercase hex characters");
        }
        out.push_back(std::move(sig));
    }
    return out;
}

[[nodiscard]]
auto StringToBytes(std::string_view text) -> std::vector<uint8_t>
{
    std::vector<uint8_t> bytes(text.size());
    if (!text.empty())
    {
        std::memcpy(bytes.data(), text.data(), text.size());
    }
    return bytes;
}

[[nodiscard]]
auto VerifyThresholdSignatures(const std::map<std::string, TrustKey, std::less<>>& keys, const RolePolicy& role,
                               std::string_view canonicalSignedBytes, const std::vector<TrustSignature>& signatures,
                               std::string_view label) -> std::expected<void, TrustError>
{
    const std::set<std::string, std::less<>> k_AllowedKeyIds(role.m_KeyIds.begin(), role.m_KeyIds.end());
    std::set<std::string, std::less<>> verifiedKeyIds;
    const std::vector<uint8_t> k_MsgBytes = StringToBytes(canonicalSignedBytes);
    const std::span<const uint8_t> k_Msg = k_MsgBytes;

    for (const auto& sig : signatures)
    {
        if (!k_AllowedKeyIds.contains(sig.m_KeyId))
        {
            continue;
        }
        const auto k_KeyIt = keys.find(sig.m_KeyId);
        if (k_KeyIt == keys.end())
        {
            continue;
        }
        if (VerifyEd25519Signature(k_KeyIt->second.m_PublicKey, k_Msg, sig.m_Signature))
        {
            verifiedKeyIds.insert(sig.m_KeyId);
        }
    }

    if (verifiedKeyIds.size() < role.m_Threshold)
    {
        return MakeTrustError(TrustErrorReason::ThresholdNotMet,
                              std::string(label) + ": verified " + std::to_string(verifiedKeyIds.size()) +
                                  " unique valid signatures, required threshold " + std::to_string(role.m_Threshold));
    }
    return {};
}

} // namespace

auto Sha256(std::span<const uint8_t> data) -> std::array<uint8_t, 32>
{
    std::array<uint32_t, 8> state = {0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
                                     0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};
    std::array<uint8_t, 64> buf{};
    size_t bufLen = 0;
    size_t pos = 0;
    while (pos < data.size())
    {
        const size_t k_Take = std::min<size_t>(64U - bufLen, data.size() - pos);
        std::copy_n(data.begin() + static_cast<ptrdiff_t>(pos), k_Take, buf.begin() + static_cast<ptrdiff_t>(bufLen));
        bufLen += k_Take;
        pos += k_Take;
        if (bufLen == 64U)
        {
            Sha256Compress(state, buf.data());
            bufLen = 0;
        }
    }
    const uint64_t k_Bits = static_cast<uint64_t>(data.size()) << 3U;
    buf[bufLen++] = 0x80U;
    if (bufLen > 56U)
    {
        std::fill(buf.begin() + static_cast<ptrdiff_t>(bufLen), buf.end(), uint8_t{0});
        Sha256Compress(state, buf.data());
        bufLen = 0;
    }
    std::fill(buf.begin() + static_cast<ptrdiff_t>(bufLen), buf.begin() + 56, uint8_t{0});
    for (size_t i = 0; i < 8U; ++i)
    {
        buf[56U + i] = static_cast<uint8_t>((k_Bits >> (56U - i * 8U)) & 0xFFU);
    }
    Sha256Compress(state, buf.data());

    std::array<uint8_t, 32> digest{};
    for (size_t i = 0; i < 8U; ++i)
    {
        digest[i * 4U] = static_cast<uint8_t>((state[i] >> 24U) & 0xFFU);
        digest[i * 4U + 1U] = static_cast<uint8_t>((state[i] >> 16U) & 0xFFU);
        digest[i * 4U + 2U] = static_cast<uint8_t>((state[i] >> 8U) & 0xFFU);
        digest[i * 4U + 3U] = static_cast<uint8_t>(state[i] & 0xFFU);
    }
    return digest;
}

auto Sha256Hex(std::span<const uint8_t> data) -> std::string
{
    return BytesToLowerHex(Sha256(data));
}

auto Sha512(std::span<const uint8_t> data) -> std::array<uint8_t, 64>
{
    Sha512Stream stream;
    stream.Update(data);
    return stream.Finalize();
}

auto DecodeLowerHex(std::string_view hex, std::span<uint8_t> out) noexcept -> bool
{
    if (hex.size() != out.size() * 2U)
    {
        return false;
    }
    for (size_t i = 0; i < out.size(); ++i)
    {
        const int k_Hi = HexNibble(hex[i * 2U]);
        const int k_Lo = HexNibble(hex[i * 2U + 1U]);
        if (k_Hi < 0 || k_Lo < 0)
        {
            return false;
        }
        out[i] = static_cast<uint8_t>((static_cast<unsigned>(k_Hi) << 4U) | static_cast<unsigned>(k_Lo));
    }
    return true;
}

auto ComputeEd25519KeyId(const std::array<uint8_t, 32>& publicKey) -> std::string
{
    const std::string k_PubHex = BytesToLowerHex(publicKey);
    const std::string k_Canonical = "{\"keytype\":\"ed25519\",\"keyval\":{\"public\":\"" + k_PubHex + "\"}}";
    return Sha256Hex(StringToBytes(k_Canonical));
}

auto VerifyEd25519Signature(const std::array<uint8_t, 32>& publicKey, std::span<const uint8_t> message,
                            const std::array<uint8_t, 64>& signature) noexcept -> bool
{
    std::array<uint8_t, 32> rBytes{};
    std::array<uint8_t, 32> sBytes{};
    std::copy_n(signature.begin(), 32, rBytes.begin());
    std::copy_n(signature.begin() + 32, 32, sBytes.begin());

    // Strict RFC 8032 §5.1.7: S must be strictly less than L.
    if (!IsLessLe(sBytes, k_Ed25519Order))
    {
        return false;
    }

    const auto k_A = EdUnpackPoint(publicKey);
    const auto k_R = EdUnpackPoint(rBytes);
    if (!k_A || !k_R)
    {
        return false;
    }

    // Reject small-order torsion points A or R ([8]P == identity) to prevent trivial forgery.
    const EdPoint k_Identity{k_Gf0, k_Gf1, k_Gf1, k_Gf0};
    const auto k_IsSmallOrder = [&k_Identity](const EdPoint& pt) noexcept -> bool
    {
        const EdPoint k_P2 = EdAdd(pt, pt);
        const EdPoint k_P4 = EdAdd(k_P2, k_P2);
        const EdPoint k_P8 = EdAdd(k_P4, k_P4);
        return EdPointsEqual(k_P8, k_Identity);
    };
    if (k_IsSmallOrder(*k_A) || k_IsSmallOrder(*k_R))
    {
        return false;
    }

    // k = SHA-512(R || A || M) mod L
    Sha512Stream stream;
    stream.Update(rBytes);
    stream.Update(publicKey);
    stream.Update(message);
    const std::array<uint8_t, 32> k_H = ReduceModL(stream.Finalize());

    const EdPoint k_Base{k_Ed25519Bx, k_Ed25519By, k_Gf1, GfMul(k_Ed25519Bx, k_Ed25519By)};
    const EdPoint k_Lhs = EdScalarMult(k_Base, sBytes);
    const EdPoint k_Rhs = EdAdd(*k_R, EdScalarMult(*k_A, k_H));
    return EdPointsEqual(k_Lhs, k_Rhs);
}

auto ParseIso8601Utc(std::string_view timestamp) -> std::expected<int64_t, TrustError>
{
    if (timestamp.size() != 20U || timestamp[4] != '-' || timestamp[7] != '-' || timestamp[10] != 'T' ||
        timestamp[13] != ':' || timestamp[16] != ':' || timestamp[19] != 'Z')
    {
        return MakeTrustError(TrustErrorReason::InvalidTimestamp,
                              "timestamp must match YYYY-MM-DDTHH:MM:SSZ: '" + std::string(timestamp) + "'");
    }
    const auto k_Year = ParseDigitRange(timestamp, 0U, 4U);
    const auto k_Month = ParseDigitRange(timestamp, 5U, 2U);
    const auto k_Day = ParseDigitRange(timestamp, 8U, 2U);
    const auto k_Hour = ParseDigitRange(timestamp, 11U, 2U);
    const auto k_Min = ParseDigitRange(timestamp, 14U, 2U);
    const auto k_Sec = ParseDigitRange(timestamp, 17U, 2U);
    if (!k_Year || !k_Month || !k_Day || !k_Hour || !k_Min || !k_Sec)
    {
        return MakeTrustError(TrustErrorReason::InvalidTimestamp, "timestamp contains non-digit component");
    }
    if (*k_Year < 1970 || *k_Month < 1 || *k_Month > 12 || *k_Day < 1 || *k_Day > DaysInMonth(*k_Year, *k_Month) ||
        *k_Hour < 0 || *k_Hour > 23 || *k_Min < 0 || *k_Min > 59 || *k_Sec < 0 || *k_Sec > 59)
    {
        return MakeTrustError(TrustErrorReason::InvalidTimestamp, "timestamp date/time value out of range");
    }
    const int64_t k_Days = DaysFromCivil(*k_Year, static_cast<unsigned>(*k_Month), static_cast<unsigned>(*k_Day));
    return k_Days * 86400 + static_cast<int64_t>(*k_Hour) * 3600 + static_cast<int64_t>(*k_Min) * 60 + *k_Sec;
}

auto ParseTrustedRootMetadata(std::string_view rootJson) -> std::expected<TrustedRootMetadata, TrustError>
{
    const auto k_Doc = ParseStrictJson(rootJson);
    if (!k_Doc || !k_Doc->IsObject())
    {
        return MakeTrustError(k_Doc ? TrustErrorReason::InvalidJson : k_Doc.error().m_Reason,
                              k_Doc ? "root metadata envelope must be a JSON object" : k_Doc.error().m_Message);
    }
    const auto* signedObj = k_Doc->Get("signed");
    if (signedObj == nullptr || !signedObj->IsObject())
    {
        return MakeTrustError(TrustErrorReason::InvalidJson, "root metadata missing 'signed' object");
    }

    const auto k_Schema = signedObj->IntegerAt("schema");
    if (!k_Schema || *k_Schema != k_TrustMetadataSchemaVersion)
    {
        return MakeTrustError(TrustErrorReason::UnsupportedSchema, "unsupported root metadata schema version");
    }
    const auto k_Type = RequireString(*signedObj, "_type", "root");
    if (!k_Type || *k_Type != "root")
    {
        return MakeTrustError(TrustErrorReason::InvalidJson, "root metadata _type must be 'root'");
    }
    const auto k_Version = RequirePositiveInt(*signedObj, "version", "root");
    const auto k_ExpiresIso = RequireString(*signedObj, "expires", "root");
    const auto k_Channel = RequireString(*signedObj, "channel", "root");
    if (!k_Version)
    {
        return std::unexpected(k_Version.error());
    }
    if (!k_ExpiresIso)
    {
        return std::unexpected(k_ExpiresIso.error());
    }
    if (!k_Channel)
    {
        return std::unexpected(k_Channel.error());
    }
    const auto k_ExpiresUtc = ParseIso8601Utc(*k_ExpiresIso);
    if (!k_ExpiresUtc)
    {
        return std::unexpected(k_ExpiresUtc.error());
    }

    const auto* keysObj = signedObj->Get("keys");
    if (keysObj == nullptr || !keysObj->IsObject() || keysObj->Members().empty())
    {
        return MakeTrustError(TrustErrorReason::InvalidKey, "root metadata missing non-empty 'keys' object");
    }

    TrustedRootMetadata root;
    root.m_Schema = *k_Schema;
    root.m_Type = *k_Type;
    root.m_Version = *k_Version;
    root.m_ExpiresIso = *k_ExpiresIso;
    root.m_ExpiresUtc = *k_ExpiresUtc;
    root.m_Channel = *k_Channel;

    for (const auto& [k_KeyId, k_KeyVal] : keysObj->Members())
    {
        if (!k_KeyVal.IsObject())
        {
            return MakeTrustError(TrustErrorReason::InvalidKey, "key entry must be an object");
        }
        const auto k_KeyType = RequireString(k_KeyVal, "keytype", "key");
        if (!k_KeyType || *k_KeyType != "ed25519")
        {
            return MakeTrustError(TrustErrorReason::InvalidKey, "only ed25519 keys are supported");
        }
        const auto* valObj = k_KeyVal.Get("keyval");
        if (valObj == nullptr || !valObj->IsObject())
        {
            return MakeTrustError(TrustErrorReason::InvalidKey, "key missing 'keyval' object");
        }
        const auto k_PubHex = RequireString(*valObj, "public", "keyval");
        if (!k_PubHex)
        {
            return std::unexpected(k_PubHex.error());
        }
        TrustKey key;
        key.m_KeyId = k_KeyId;
        key.m_KeyType = *k_KeyType;
        if (!DecodeLowerHex(*k_PubHex, key.m_PublicKey))
        {
            return MakeTrustError(TrustErrorReason::InvalidKey, "ed25519 public key must be 64 lowercase hex chars");
        }
        const std::string k_ComputedId = ComputeEd25519KeyId(key.m_PublicKey);
        if (k_ComputedId != k_KeyId)
        {
            std::string msg = "keyid '";
            msg += k_KeyId;
            msg += "' does not match computed SHA-256 id '";
            msg += k_ComputedId;
            msg += '\'';
            return MakeTrustError(TrustErrorReason::InvalidKey, std::move(msg));
        }
        root.m_Keys.emplace(k_KeyId, std::move(key));
    }

    const auto* rolesObj = signedObj->Get("roles");
    if (rolesObj == nullptr || !rolesObj->IsObject())
    {
        return MakeTrustError(TrustErrorReason::InvalidJson, "root metadata missing 'roles' object");
    }
    const auto k_RootRole = ParseRolePolicy(*rolesObj, "root", root.m_Keys);
    const auto k_TargetsRole = ParseRolePolicy(*rolesObj, "targets", root.m_Keys);
    const auto k_SnapshotRole = ParseRolePolicy(*rolesObj, "snapshot", root.m_Keys);
    const auto k_TimestampRole = ParseRolePolicy(*rolesObj, "timestamp", root.m_Keys);
    if (!k_RootRole)
    {
        return std::unexpected(k_RootRole.error());
    }
    if (!k_TargetsRole)
    {
        return std::unexpected(k_TargetsRole.error());
    }
    if (!k_SnapshotRole)
    {
        return std::unexpected(k_SnapshotRole.error());
    }
    if (!k_TimestampRole)
    {
        return std::unexpected(k_TimestampRole.error());
    }
    root.m_RootRole = *k_RootRole;
    root.m_TargetsRole = *k_TargetsRole;
    root.m_SnapshotRole = *k_SnapshotRole;
    root.m_TimestampRole = *k_TimestampRole;

    const auto k_Sigs = ParseSignatures(*k_Doc);
    if (!k_Sigs)
    {
        return std::unexpected(k_Sigs.error());
    }
    root.m_Signatures = *k_Sigs;
    DumpCanonicalJson(*signedObj, root.m_CanonicalSignedBytes);
    return root;
}

auto ParseReleaseTargetsMetadata(std::string_view targetsJson) -> std::expected<ReleaseTargetsMetadata, TrustError>
{
    const auto k_Doc = ParseStrictJson(targetsJson);
    if (!k_Doc || !k_Doc->IsObject())
    {
        return MakeTrustError(k_Doc ? TrustErrorReason::InvalidJson : k_Doc.error().m_Reason,
                              k_Doc ? "targets metadata envelope must be a JSON object" : k_Doc.error().m_Message);
    }
    const auto* signedObj = k_Doc->Get("signed");
    if (signedObj == nullptr || !signedObj->IsObject())
    {
        return MakeTrustError(TrustErrorReason::InvalidJson, "targets metadata missing 'signed' object");
    }

    const auto k_Schema = signedObj->IntegerAt("schema");
    if (!k_Schema || *k_Schema != k_TrustMetadataSchemaVersion)
    {
        return MakeTrustError(TrustErrorReason::UnsupportedSchema, "unsupported targets metadata schema version");
    }
    const auto k_Type = RequireString(*signedObj, "_type", "targets");
    if (!k_Type || *k_Type != "targets")
    {
        return MakeTrustError(TrustErrorReason::InvalidJson, "targets metadata _type must be 'targets'");
    }
    const auto k_Version = RequirePositiveInt(*signedObj, "version", "targets");
    const auto k_ExpiresIso = RequireString(*signedObj, "expires", "targets");
    const auto k_Channel = RequireString(*signedObj, "channel", "targets");
    if (!k_Version)
    {
        return std::unexpected(k_Version.error());
    }
    if (!k_ExpiresIso)
    {
        return std::unexpected(k_ExpiresIso.error());
    }
    if (!k_Channel)
    {
        return std::unexpected(k_Channel.error());
    }
    const auto k_ExpiresUtc = ParseIso8601Utc(*k_ExpiresIso);
    if (!k_ExpiresUtc)
    {
        return std::unexpected(k_ExpiresUtc.error());
    }

    const auto* targetsObj = signedObj->Get("targets");
    if (targetsObj == nullptr || !targetsObj->IsObject())
    {
        return MakeTrustError(TrustErrorReason::InvalidJson, "targets metadata missing 'targets' object");
    }

    ReleaseTargetsMetadata meta;
    meta.m_Schema = *k_Schema;
    meta.m_Type = *k_Type;
    meta.m_Version = *k_Version;
    meta.m_ExpiresIso = *k_ExpiresIso;
    meta.m_ExpiresUtc = *k_ExpiresUtc;
    meta.m_Channel = *k_Channel;

    for (const auto& [k_Name, k_Entry] : targetsObj->Members())
    {
        if (!k_Entry.IsObject())
        {
            return MakeTrustError(TrustErrorReason::InvalidJson, "target record must be an object");
        }
        const auto k_Len = RequirePositiveInt(k_Entry, "length", k_Name);
        if (!k_Len)
        {
            return std::unexpected(k_Len.error());
        }
        const auto* hashesObj = k_Entry.Get("hashes");
        if (hashesObj == nullptr || !hashesObj->IsObject())
        {
            return MakeTrustError(TrustErrorReason::InvalidDigest, "target missing 'hashes' object");
        }
        const auto k_Sha = RequireString(*hashesObj, "sha256", k_Name);
        if (!k_Sha || !IsValidSha256Hex(*k_Sha))
        {
            return MakeTrustError(TrustErrorReason::InvalidDigest, "target sha256 must be 64 lowercase hex chars");
        }
        const auto* customObj = k_Entry.Get("custom");
        if (customObj == nullptr || !customObj->IsObject())
        {
            return MakeTrustError(TrustErrorReason::InvalidJson, "target missing 'custom' metadata object");
        }
        const auto k_RecChannel = RequireString(*customObj, "channel", "target.custom");
        const auto k_Seq = RequirePositiveInt(*customObj, "sequence", "target.custom");
        const auto k_Ver = RequireString(*customObj, "version", "target.custom");
        const auto k_Flavor = RequireString(*customObj, "flavor", "target.custom");
        const auto k_Host = RequireString(*customObj, "host", "target.custom");
        const auto k_Profile = RequireString(*customObj, "targetProfile", "target.custom");
        const auto k_RuntimeAbiInt = RequirePositiveInt(*customObj, "runtimeAbi", "target.custom");
        const auto k_Url = RequireString(*customObj, "immutableUrl", "target.custom");
        if (!k_RecChannel || !k_Seq || !k_Ver || !k_Flavor || !k_Host || !k_Profile || !k_RuntimeAbiInt || !k_Url)
        {
            return MakeTrustError(
                TrustErrorReason::InvalidJson,
                "target.custom missing required compatibility binding fields (runtimeAbi must be positive integer)");
        }
        const std::string k_RuntimeAbi = std::to_string(*k_RuntimeAbiInt);
        const auto* compatArr = customObj->Get("compatibleCompilerVersions");
        if (compatArr == nullptr || !compatArr->IsArray() || compatArr->Items().empty())
        {
            return MakeTrustError(TrustErrorReason::InvalidJson,
                                  "target.custom missing non-empty compatibleCompilerVersions array");
        }
        TargetReleaseRecord rec;
        rec.m_TargetName = k_Name;
        rec.m_LengthBytes = *k_Len;
        rec.m_Sha256 = *k_Sha;
        rec.m_Channel = *k_RecChannel;
        rec.m_Sequence = *k_Seq;
        rec.m_Version = *k_Ver;
        rec.m_Flavor = *k_Flavor;
        rec.m_Host = *k_Host;
        rec.m_TargetProfile = *k_Profile;
        rec.m_RuntimeAbi = k_RuntimeAbi;
        rec.m_ImmutableUrl = *k_Url;
        for (const auto& v : compatArr->Items())
        {
            if (!v.IsString() || v.Text().empty())
            {
                return MakeTrustError(TrustErrorReason::InvalidJson,
                                      "compatibleCompilerVersions entries must be non-empty strings");
            }
            rec.m_CompatibleCompilerVersions.push_back(v.Text());
        }
        if (rec.m_Channel != meta.m_Channel)
        {
            return MakeTrustError(TrustErrorReason::ChannelMismatch,
                                  "target record channel conflicts with targets metadata channel");
        }
        meta.m_Targets.push_back(std::move(rec));
    }

    const auto k_Sigs = ParseSignatures(*k_Doc);
    if (!k_Sigs)
    {
        return std::unexpected(k_Sigs.error());
    }
    meta.m_Signatures = *k_Sigs;
    DumpCanonicalJson(*signedObj, meta.m_CanonicalSignedBytes);
    return meta;
}

auto TrustState::CanUseInstalledOffline(std::string_view targetId) const noexcept -> bool
{
    return std::find(m_InstalledVerifiedTargetIds.begin(), m_InstalledVerifiedTargetIds.end(), targetId) !=
           m_InstalledVerifiedTargetIds.end();
}

auto TrustStore::IsMetadataStale(int64_t nowUtc) const noexcept -> bool
{
    if (!m_State.m_HasTrustedRoot)
    {
        return true;
    }
    if (nowUtc > m_State.m_RootExpiresUtc)
    {
        return true;
    }
    if (m_Targets && nowUtc > m_State.m_TargetsExpiresUtc)
    {
        return true;
    }
    return false;
}

auto TrustStore::ProvisionInitialRoot(std::string_view rootJson, int64_t nowUtc) -> std::expected<void, TrustError>
{
    if (m_State.m_HasTrustedRoot)
    {
        return MakeTrustError(TrustErrorReason::RootRotationInvalid,
                              "trusted root already provisioned; use RotateRoot for updates");
    }
    auto parsed = ParseTrustedRootMetadata(rootJson);
    if (!parsed)
    {
        return std::unexpected(parsed.error());
    }
    if (nowUtc > parsed->m_ExpiresUtc)
    {
        return MakeTrustError(TrustErrorReason::MetadataExpired, "initial root metadata is expired");
    }
    if (const auto k_Ok = VerifyThresholdSignatures(parsed->m_Keys, parsed->m_RootRole, parsed->m_CanonicalSignedBytes,
                                                    parsed->m_Signatures, "initial root self-signature");
        !k_Ok)
    {
        return std::unexpected(k_Ok.error());
    }
    m_State.m_HasTrustedRoot = true;
    m_State.m_Channel = parsed->m_Channel;
    m_State.m_RootVersion = parsed->m_Version;
    m_State.m_RootExpiresUtc = parsed->m_ExpiresUtc;
    m_State.m_LastTrustedRootJson = std::string(rootJson);
    m_Root = std::move(*parsed);
    return {};
}

auto TrustStore::RotateRoot(std::string_view nextRootJson, int64_t nowUtc) -> std::expected<void, TrustError>
{
    if (!m_Root || !m_State.m_HasTrustedRoot)
    {
        return MakeTrustError(TrustErrorReason::AutomatedAcquisitionDisabled,
                              "cannot rotate root: no trusted root provisioned");
    }
    auto next = ParseTrustedRootMetadata(nextRootJson);
    if (!next)
    {
        return std::unexpected(next.error());
    }
    if (next->m_Channel != m_Root->m_Channel)
    {
        return MakeTrustError(TrustErrorReason::ChannelMismatch, "root rotation channel mismatch");
    }
    if (next->m_Version <= m_Root->m_Version)
    {
        return MakeTrustError(TrustErrorReason::VersionRollback,
                              "root rotation rejected: version " + std::to_string(next->m_Version) +
                                  " is not newer than current " + std::to_string(m_Root->m_Version));
    }
    if (next->m_Version != m_Root->m_Version + 1U)
    {
        return MakeTrustError(TrustErrorReason::RootRotationInvalid,
                              "root rotation must advance strictly from version " + std::to_string(m_Root->m_Version) +
                                  " to " + std::to_string(m_Root->m_Version + 1U));
    }
    // Dual threshold requirement: signed by threshold of previous root N AND new root N+1.
    if (const auto k_OldOk = VerifyThresholdSignatures(m_Root->m_Keys, m_Root->m_RootRole, next->m_CanonicalSignedBytes,
                                                       next->m_Signatures, "root rotation previous-root verification");
        !k_OldOk)
    {
        return MakeTrustError(TrustErrorReason::RootRotationInvalid, k_OldOk.error().m_Message);
    }
    if (const auto k_NewOk = VerifyThresholdSignatures(next->m_Keys, next->m_RootRole, next->m_CanonicalSignedBytes,
                                                       next->m_Signatures, "root rotation new-root verification");
        !k_NewOk)
    {
        return MakeTrustError(TrustErrorReason::RootRotationInvalid, k_NewOk.error().m_Message);
    }
    if (nowUtc > next->m_ExpiresUtc)
    {
        return MakeTrustError(TrustErrorReason::MetadataExpired, "rotated root metadata is expired");
    }

    m_State.m_RootVersion = next->m_Version;
    m_State.m_RootExpiresUtc = next->m_ExpiresUtc;
    m_State.m_LastTrustedRootJson = std::string(nextRootJson);
    m_Root = std::move(*next);
    // Drop cached targets metadata if it no longer verifies under the rotated root's targets role.
    if (m_Targets)
    {
        const auto k_StillValid =
            VerifyThresholdSignatures(m_Root->m_Keys, m_Root->m_TargetsRole, m_Targets->m_CanonicalSignedBytes,
                                      m_Targets->m_Signatures, "re-verify cached targets under rotated root");
        if (!k_StillValid || m_Targets->m_Channel != m_Root->m_Channel)
        {
            m_Targets.reset();
            m_State.m_TargetsVersion = 0;
            m_State.m_TargetsExpiresUtc = 0;
            m_State.m_LastTrustedTargetsJson.clear();
        }
    }
    return {};
}

auto TrustStore::VerifyAndUpdateTargets(std::string_view targetsJson, int64_t nowUtc)
    -> std::expected<ReleaseTargetsMetadata, TrustError>
{
    if (!m_Root || !m_State.m_HasTrustedRoot)
    {
        return MakeTrustError(TrustErrorReason::AutomatedAcquisitionDisabled,
                              "automated acquisition disabled: no trusted root provisioned");
    }
    if (nowUtc > m_Root->m_ExpiresUtc)
    {
        return MakeTrustError(TrustErrorReason::MetadataExpired,
                              "active trusted root metadata has expired; rotate root before acquiring targets");
    }
    auto parsed = ParseReleaseTargetsMetadata(targetsJson);
    if (!parsed)
    {
        return std::unexpected(parsed.error());
    }
    if (parsed->m_Channel != m_Root->m_Channel)
    {
        return MakeTrustError(TrustErrorReason::ChannelMismatch,
                              "targets metadata channel does not match trusted root");
    }
    if (const auto k_SigOk =
            VerifyThresholdSignatures(m_Root->m_Keys, m_Root->m_TargetsRole, parsed->m_CanonicalSignedBytes,
                                      parsed->m_Signatures, "targets role verification");
        !k_SigOk)
    {
        return std::unexpected(k_SigOk.error());
    }
    if (m_Targets)
    {
        if (parsed->m_Version < m_Targets->m_Version)
        {
            return MakeTrustError(TrustErrorReason::VersionRollback, "targets metadata rollback rejected: version " +
                                                                         std::to_string(parsed->m_Version) + " < " +
                                                                         std::to_string(m_Targets->m_Version));
        }
        if (parsed->m_Version == m_Targets->m_Version &&
            parsed->m_CanonicalSignedBytes != m_Targets->m_CanonicalSignedBytes)
        {
            return MakeTrustError(TrustErrorReason::VersionRollback, "targets metadata version " +
                                                                         std::to_string(parsed->m_Version) +
                                                                         " reused with different payload");
        }
    }
    if (nowUtc > parsed->m_ExpiresUtc)
    {
        return MakeTrustError(TrustErrorReason::MetadataExpired, "targets metadata is expired");
    }

    m_State.m_TargetsVersion = parsed->m_Version;
    m_State.m_TargetsExpiresUtc = parsed->m_ExpiresUtc;
    m_State.m_LastTrustedTargetsJson = std::string(targetsJson);
    m_Targets = *parsed;
    return *parsed;
}

auto TrustStore::ResolveCompatibleTarget(const TargetQuery& query, int64_t nowUtc) const
    -> std::expected<TargetReleaseRecord, TrustError>
{
    if (!m_Root || !m_State.m_HasTrustedRoot)
    {
        return MakeTrustError(TrustErrorReason::AutomatedAcquisitionDisabled,
                              "automated acquisition disabled: no trusted root provisioned");
    }
    if (nowUtc > m_Root->m_ExpiresUtc)
    {
        return MakeTrustError(TrustErrorReason::MetadataExpired, "trusted root metadata expired");
    }
    if (!m_Targets)
    {
        return MakeTrustError(TrustErrorReason::TargetNotFound, "no verified targets metadata loaded");
    }
    if (nowUtc > m_Targets->m_ExpiresUtc)
    {
        return MakeTrustError(TrustErrorReason::MetadataExpired, "targets metadata expired");
    }
    if (query.m_Channel != m_Targets->m_Channel)
    {
        return MakeTrustError(TrustErrorReason::ChannelMismatch, "requested channel does not match trusted channel");
    }

    bool sawProfileMatch = false;
    for (const auto& rec : m_Targets->m_Targets)
    {
        if (rec.m_Host != query.m_Host || rec.m_Flavor != query.m_Flavor ||
            rec.m_TargetProfile != query.m_TargetProfile)
        {
            continue;
        }
        sawProfileMatch = true;
        if (rec.m_RuntimeAbi != query.m_RuntimeAbi)
        {
            continue;
        }
        const bool k_CompilerMatch =
            std::find(rec.m_CompatibleCompilerVersions.begin(), rec.m_CompatibleCompilerVersions.end(),
                      query.m_CompilerVersion) != rec.m_CompatibleCompilerVersions.end();
        if (!k_CompilerMatch)
        {
            continue;
        }
        return rec;
    }

    if (sawProfileMatch)
    {
        return MakeTrustError(TrustErrorReason::CompatibilityMismatch,
                              "target found for profile but runtimeAbi or compilerVersion is incompatible");
    }
    return MakeTrustError(TrustErrorReason::TargetNotFound, "no compatible authenticated target found");
}

auto TrustStore::VerifyArtifactBytes(const TargetReleaseRecord& record, std::span<const uint8_t> artifactBytes) const
    -> std::expected<void, TrustError>
{
    if (artifactBytes.size() != record.m_LengthBytes)
    {
        return MakeTrustError(TrustErrorReason::SizeMismatch,
                              "artifact byte length " + std::to_string(artifactBytes.size()) +
                                  " does not match signed length " + std::to_string(record.m_LengthBytes));
    }
    const std::string k_Actual = Sha256Hex(artifactBytes);
    if (k_Actual != record.m_Sha256)
    {
        return MakeTrustError(TrustErrorReason::DigestMismatch,
                              "artifact SHA-256 mismatch: expected " + record.m_Sha256 + ", got " + k_Actual);
    }
    return {};
}

void TrustStore::RecordInstalledVerified(std::string targetId)
{
    if (std::find(m_State.m_InstalledVerifiedTargetIds.begin(), m_State.m_InstalledVerifiedTargetIds.end(), targetId) ==
        m_State.m_InstalledVerifiedTargetIds.end())
    {
        m_State.m_InstalledVerifiedTargetIds.push_back(std::move(targetId));
    }
}

auto TrustStore::CheckInstalledOffline(std::string_view targetId, int64_t /*nowUtc*/) const noexcept -> bool
{
    // Offline durability invariant: previously verified installed bytes stay usable even after
    // remote update metadata expires. New remote acquisitions still require fresh metadata.
    return m_State.CanUseInstalledOffline(targetId);
}

auto TrustStore::SaveStateJson() const -> std::string
{
    Protocol::Json doc = Protocol::Json::Object();
    doc.Set("schema", Protocol::Json::Number(k_TrustMetadataSchemaVersion));
    doc.Set("hasTrustedRoot", Protocol::Json::Boolean(m_State.m_HasTrustedRoot));
    doc.Set("channel", Protocol::Json::String(m_State.m_Channel));
    doc.Set("rootVersion", Protocol::Json::Number(static_cast<int64_t>(m_State.m_RootVersion)));
    doc.Set("rootExpiresUtc", Protocol::Json::Number(m_State.m_RootExpiresUtc));
    doc.Set("targetsVersion", Protocol::Json::Number(static_cast<int64_t>(m_State.m_TargetsVersion)));
    doc.Set("targetsExpiresUtc", Protocol::Json::Number(m_State.m_TargetsExpiresUtc));
    doc.Set("lastTrustedRootJson", Protocol::Json::String(m_State.m_LastTrustedRootJson));
    doc.Set("lastTrustedTargetsJson", Protocol::Json::String(m_State.m_LastTrustedTargetsJson));
    Protocol::Json installed = Protocol::Json::Array();
    for (const auto& id : m_State.m_InstalledVerifiedTargetIds)
    {
        installed.Push(Protocol::Json::String(id));
    }
    doc.Set("installedVerifiedTargetIds", std::move(installed));
    return doc.Dump();
}

auto TrustStore::LoadStateJson(std::string_view jsonText) -> std::expected<TrustStore, TrustError>
{
    const auto k_Doc = ParseStrictJson(jsonText);
    if (!k_Doc || !k_Doc->IsObject())
    {
        return MakeTrustError(k_Doc ? TrustErrorReason::InvalidJson : k_Doc.error().m_Reason,
                              k_Doc ? "trust state must be a JSON object" : k_Doc.error().m_Message);
    }
    const auto k_Schema = k_Doc->IntegerAt("schema");
    if (!k_Schema || *k_Schema != k_TrustMetadataSchemaVersion)
    {
        return MakeTrustError(TrustErrorReason::UnsupportedSchema, "unsupported trust state schema version");
    }
    const auto* hasRoot = k_Doc->Get("hasTrustedRoot");
    if (hasRoot == nullptr || !hasRoot->IsBoolean())
    {
        return MakeTrustError(TrustErrorReason::InvalidJson, "trust state missing boolean hasTrustedRoot");
    }

    TrustStore store;
    if (hasRoot->AsBoolean())
    {
        const auto* rootJson = k_Doc->StringAt("lastTrustedRootJson");
        if (rootJson == nullptr || rootJson->empty())
        {
            return MakeTrustError(TrustErrorReason::InvalidJson, "trust state missing lastTrustedRootJson");
        }
        auto parsedRoot = ParseTrustedRootMetadata(*rootJson);
        if (!parsedRoot)
        {
            return std::unexpected(parsedRoot.error());
        }
        if (const auto k_Ok = VerifyThresholdSignatures(parsedRoot->m_Keys, parsedRoot->m_RootRole,
                                                        parsedRoot->m_CanonicalSignedBytes, parsedRoot->m_Signatures,
                                                        "stored root verification");
            !k_Ok)
        {
            return std::unexpected(k_Ok.error());
        }
        store.m_State.m_HasTrustedRoot = true;
        store.m_State.m_Channel = parsedRoot->m_Channel;
        store.m_State.m_RootVersion = parsedRoot->m_Version;
        store.m_State.m_RootExpiresUtc = parsedRoot->m_ExpiresUtc;
        store.m_State.m_LastTrustedRootJson = *rootJson;
        store.m_Root = std::move(*parsedRoot);

        if (const auto* targetsJson = k_Doc->StringAt("lastTrustedTargetsJson");
            targetsJson != nullptr && !targetsJson->empty())
        {
            auto parsedTargets = ParseReleaseTargetsMetadata(*targetsJson);
            if (!parsedTargets)
            {
                return std::unexpected(parsedTargets.error());
            }
            if (parsedTargets->m_Channel != store.m_Root->m_Channel)
            {
                return MakeTrustError(TrustErrorReason::ChannelMismatch,
                                      "stored targets channel conflicts with stored root");
            }
            if (const auto k_Ok = VerifyThresholdSignatures(store.m_Root->m_Keys, store.m_Root->m_TargetsRole,
                                                            parsedTargets->m_CanonicalSignedBytes,
                                                            parsedTargets->m_Signatures, "stored targets verification");
                !k_Ok)
            {
                return std::unexpected(k_Ok.error());
            }
            store.m_State.m_TargetsVersion = parsedTargets->m_Version;
            store.m_State.m_TargetsExpiresUtc = parsedTargets->m_ExpiresUtc;
            store.m_State.m_LastTrustedTargetsJson = *targetsJson;
            store.m_Targets = std::move(*parsedTargets);
        }
    }

    if (const auto* installedArr = k_Doc->Get("installedVerifiedTargetIds"))
    {
        if (!installedArr->IsArray())
        {
            return MakeTrustError(TrustErrorReason::InvalidJson, "installedVerifiedTargetIds must be an array");
        }
        for (const auto& item : installedArr->Items())
        {
            if (!item.IsString() || item.Text().empty())
            {
                return MakeTrustError(TrustErrorReason::InvalidJson,
                                      "installedVerifiedTargetIds entries must be non-empty strings");
            }
            store.RecordInstalledVerified(item.Text());
        }
    }

    return store;
}

} // namespace Agni::Toolchain
