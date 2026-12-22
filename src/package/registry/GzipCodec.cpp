#include "package/registry/GzipCodec.hpp"

#include "package/registry/Common.hpp"
#include "package/Error.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <string>

namespace Agni::Project::RegistryInternal
{
namespace
{

auto Crc32Ieee(const uint8_t* data, size_t len) -> uint32_t
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i)
    {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b)
        {
            crc = (crc >> 1U) ^ ((crc & 1U) ? 0xEDB88320u : 0U);
        }
    }
    return ~crc;
}

auto ReadLe16(const uint8_t* p) -> uint16_t
{
    return static_cast<uint16_t>(p[0]) | static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8U);
}

constexpr std::array<uint16_t, 29> k_LenBase{3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                             31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
constexpr std::array<uint8_t, 29> k_LenExtra{0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                             2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
constexpr std::array<uint16_t, 30> k_DistBase{1,    2,    3,    4,    5,    7,    9,    13,    17,    25,
                                              33,   49,   65,   97,   129,  193,  257,  385,   513,   769,
                                              1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
constexpr std::array<uint8_t, 30> k_DistExtra{0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                                              6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

auto BitReverse(uint32_t code, int bits) -> uint32_t
{
    uint32_t rev = 0;
    for (int i = 0; i < bits; ++i)
    {
        rev = (rev << 1U) | (code & 1U);
        code >>= 1U;
    }
    return rev;
}

struct BitWriter
{
    std::vector<uint8_t>& m_Out;
    uint64_t m_Buf = 0;
    int m_Cnt = 0;

    void WriteBits(uint32_t bits, int count)
    {
        m_Buf |= static_cast<uint64_t>(bits) << static_cast<unsigned>(m_Cnt);
        m_Cnt += count;
        while (m_Cnt >= 8)
        {
            m_Out.push_back(static_cast<uint8_t>(m_Buf & 0xFFU));
            m_Buf >>= 8U;
            m_Cnt -= 8;
        }
    }

    void Flush()
    {
        if (m_Cnt > 0)
        {
            m_Out.push_back(static_cast<uint8_t>(m_Buf & 0xFFU));
            m_Buf = 0;
            m_Cnt = 0;
        }
    }
};

void EmitFixedLitLen(BitWriter& bw, uint16_t sym)
{
    uint32_t code = 0;
    int bits = 0;
    if (sym <= 143U)
    {
        code = 0x30U + static_cast<uint32_t>(sym);
        bits = 8;
    }
    else if (sym <= 255U)
    {
        code = 0x190U + static_cast<uint32_t>(sym - 144U);
        bits = 9;
    }
    else if (sym <= 279U)
    {
        code = static_cast<uint32_t>(sym - 256U);
        bits = 7;
    }
    else
    {
        code = 0xC0U + static_cast<uint32_t>(sym - 280U);
        bits = 8;
    }
    bw.WriteBits(BitReverse(code, bits), bits);
}

void EmitFixedDist(BitWriter& bw, uint16_t sym)
{
    bw.WriteBits(BitReverse(static_cast<uint32_t>(sym), 5), 5);
}

void EmitMatch(BitWriter& bw, uint32_t len, uint32_t dist)
{
    if (len == 258U)
    {
        EmitFixedLitLen(bw, 285U);
    }
    else
    {
        size_t lIdx = 0;
        while (lIdx + 1U < k_LenBase.size() - 1U && len >= k_LenBase[lIdx + 1U])
        {
            ++lIdx;
        }
        EmitFixedLitLen(bw, static_cast<uint16_t>(257U + lIdx));
        const int k_Lex = static_cast<int>(k_LenExtra[lIdx]);
        if (k_Lex > 0)
        {
            bw.WriteBits(len - k_LenBase[lIdx], k_Lex);
        }
    }
    size_t dIdx = 0;
    while (dIdx + 1U < k_DistBase.size() && dist >= k_DistBase[dIdx + 1U])
    {
        ++dIdx;
    }
    EmitFixedDist(bw, static_cast<uint16_t>(dIdx));
    const int k_Dex = static_cast<int>(k_DistExtra[dIdx]);
    if (k_Dex > 0)
    {
        bw.WriteBits(dist - k_DistBase[dIdx], k_Dex);
    }
}

auto ReadLe32(const uint8_t* p) -> uint32_t
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8U) | (static_cast<uint32_t>(p[2]) << 16U) |
           (static_cast<uint32_t>(p[3]) << 24U);
}

} // namespace

void WriteLe16(std::vector<uint8_t>& out, uint16_t v)
{
    out.push_back(static_cast<uint8_t>(v & 0xFFU));
    out.push_back(static_cast<uint8_t>((static_cast<unsigned>(v) >> 8U) & 0xFFU));
}

void WriteLe32(std::vector<uint8_t>& out, uint32_t v)
{
    out.push_back(static_cast<uint8_t>(v & 0xFFU));
    out.push_back(static_cast<uint8_t>((static_cast<unsigned>(v) >> 8U) & 0xFFU));
    out.push_back(static_cast<uint8_t>((v >> 16U) & 0xFFU));
    out.push_back(static_cast<uint8_t>((v >> 24U) & 0xFFU));
}

void BitStream::Ensure(int need)
{
    while (m_BitCnt < need && m_BytePos < m_Size)
    {
        m_BitBuf |= static_cast<uint64_t>(m_Data[m_BytePos++]) << static_cast<unsigned>(m_BitCnt);
        m_BitCnt += 8;
    }
}

auto BitStream::ReadBits(int n) -> std::expected<uint32_t, Error>
{
    if (n == 0)
    {
        return 0;
    }
    Ensure(n);
    if (m_BitCnt < n)
    {
        return RegError("PKG0007", "truncated compressed archive stream");
    }
    const uint32_t k_V = static_cast<uint32_t>(m_BitBuf & ((uint64_t{1} << static_cast<unsigned>(n)) - 1U));
    m_BitBuf >>= static_cast<unsigned>(n);
    m_BitCnt -= n;
    return k_V;
}

void BitStream::AlignByte()
{
    const int k_Drop = static_cast<int>(static_cast<unsigned>(m_BitCnt) & 7U);
    m_BitBuf >>= static_cast<unsigned>(k_Drop);
    m_BitCnt -= k_Drop;
}

auto BitStream::ReadBytes(uint8_t* dst, size_t n) -> std::expected<void, Error>
{
    AlignByte();
    while (m_BitCnt >= 8 && n > 0)
    {
        *dst++ = static_cast<uint8_t>(m_BitBuf & 0xFFU);
        m_BitBuf >>= 8U;
        m_BitCnt -= 8;
        --n;
    }
    if (m_BytePos + n > m_Size)
    {
        return RegError("PKG0007", "truncated compressed archive stream");
    }
    if (n > 0)
    {
        std::memcpy(dst, m_Data + m_BytePos, n);
        m_BytePos += n;
    }
    return {};
}

auto HuffTable::Build(const uint8_t* lengths, size_t numSyms) -> std::expected<void, Error>
{
    m_Counts.fill(0);
    for (size_t i = 0; i < numSyms; ++i)
    {
        if (lengths[i] > k_MaxBits)
        {
            return RegError("PKG0007", "invalid Huffman code length in archive");
        }
        if (lengths[i] > 0)
        {
            ++m_Counts[lengths[i]];
        }
    }
    std::array<uint16_t, k_MaxBits + 1> offsets{};
    int left = 1;
    uint16_t total = 0;
    for (int b = 1; b <= k_MaxBits; ++b)
    {
        left = static_cast<int>(static_cast<unsigned>(left) << 1U);
        left -= static_cast<int>(m_Counts[static_cast<size_t>(b)]);
        if (left < 0)
        {
            return RegError("PKG0007", "oversubscribed Huffman code table in archive");
        }
        offsets[static_cast<size_t>(b)] = total;
        total = static_cast<uint16_t>(total + m_Counts[static_cast<size_t>(b)]);
    }
    m_Symbols.assign(total, 0);
    for (size_t s = 0; s < numSyms; ++s)
    {
        const uint8_t k_Len = lengths[s];
        if (k_Len > 0)
        {
            m_Symbols[offsets[k_Len]++] = static_cast<uint16_t>(s);
        }
    }
    return {};
}

auto HuffTable::Decode(BitStream& bs) const -> std::expected<uint16_t, Error>
{
    uint32_t code = 0;
    uint32_t first = 0;
    size_t index = 0;
    for (int len = 1; len <= k_MaxBits; ++len)
    {
        const auto k_Bit = bs.ReadBits(1);
        if (!k_Bit)
        {
            return std::unexpected(k_Bit.error());
        }
        code |= *k_Bit;
        const uint32_t k_Count = m_Counts[static_cast<size_t>(len)];
        if (code < first + k_Count)
        {
            return m_Symbols[index + static_cast<size_t>(code - first)];
        }
        index += k_Count;
        first += k_Count;
        first <<= 1U;
        code <<= 1U;
    }
    return RegError("PKG0007", "invalid Huffman symbol in archive");
}

auto GunzipBounded(const std::vector<uint8_t>& gz, size_t maxOut) -> std::expected<std::vector<uint8_t>, Error>
{
    if (gz.size() < 18 || gz[0] != 0x1FU || gz[1] != 0x8BU || gz[2] != 0x08U)
    {
        return RegError("PKG0007", "archive is not a valid gzip stream");
    }
    const uint8_t k_Flg = gz[3];
    if ((k_Flg & 0xE0U) != 0)
    {
        return RegError("PKG0007", "gzip header uses unsupported reserved flags");
    }
    size_t pos = 10;
    if ((k_Flg & 0x04U) != 0)
    { // FEXTRA
        if (pos + 2 > gz.size())
        {
            return RegError("PKG0007", "truncated gzip header");
        }
        const uint16_t k_Xlen = ReadLe16(gz.data() + pos);
        pos += 2U + k_Xlen;
    }
    if ((k_Flg & 0x08U) != 0)
    { // FNAME
        while (pos < gz.size() && gz[pos] != 0)
        {
            ++pos;
        }
        ++pos;
    }
    if ((k_Flg & 0x10U) != 0)
    { // FCOMMENT
        while (pos < gz.size() && gz[pos] != 0)
        {
            ++pos;
        }
        ++pos;
    }
    if ((k_Flg & 0x02U) != 0)
    { // FHCRC
        pos += 2;
    }
    if (pos + 8 > gz.size())
    {
        return RegError("PKG0007", "truncated gzip header");
    }

    BitStream bs{gz.data(), gz.size(), pos, 0, 0};
    std::vector<uint8_t> out;

    static constexpr std::array<uint8_t, 19> k_ClenOrder{16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                                         11, 4,  12, 3, 13, 2, 14, 1, 15};

    uint32_t bfinal = 0;
    do
    {
        const auto k_Bf = bs.ReadBits(1);
        if (!k_Bf)
        {
            return std::unexpected(k_Bf.error());
        }
        bfinal = *k_Bf;
        const auto k_Bt = bs.ReadBits(2);
        if (!k_Bt)
        {
            return std::unexpected(k_Bt.error());
        }
        const uint32_t k_Btype = *k_Bt;
        if (k_Btype == 3U)
        {
            return RegError("PKG0007", "invalid deflate block type in archive");
        }
        if (k_Btype == 0U)
        {
            std::array<uint8_t, 4> hdr{};
            if (auto ok = bs.ReadBytes(hdr.data(), 4); !ok)
            {
                return std::unexpected(ok.error());
            }
            const uint16_t k_Len = ReadLe16(hdr.data());
            const uint16_t k_Nlen = ReadLe16(hdr.data() + 2);
            if (static_cast<uint16_t>(k_Len ^ 0xFFFFU) != k_Nlen)
            {
                return RegError("PKG0007", "corrupt uncompressed block length in archive");
            }
            if (out.size() + k_Len > maxOut)
            {
                return RegError("PKG0007", "archive uncompressed size exceeds 64 MiB limit");
            }
            const size_t k_Old = out.size();
            out.resize(k_Old + k_Len);
            if (k_Len > 0)
            {
                if (auto ok = bs.ReadBytes(out.data() + k_Old, k_Len); !ok)
                {
                    return std::unexpected(ok.error());
                }
            }
            continue;
        }
        HuffTable litlenTab;
        HuffTable distTab;
        if (k_Btype == 1U)
        {
            std::array<uint8_t, 288> ll{};
            for (int i = 0; i <= 143; ++i)
            {
                ll[static_cast<size_t>(i)] = 8;
            }
            for (int i = 144; i <= 255; ++i)
            {
                ll[static_cast<size_t>(i)] = 9;
            }
            for (int i = 256; i <= 279; ++i)
            {
                ll[static_cast<size_t>(i)] = 7;
            }
            for (int i = 280; i <= 287; ++i)
            {
                ll[static_cast<size_t>(i)] = 8;
            }
            if (auto ok = litlenTab.Build(ll.data(), ll.size()); !ok)
            {
                return std::unexpected(ok.error());
            }
            std::array<uint8_t, 32> dl{};
            dl.fill(5);
            if (auto ok = distTab.Build(dl.data(), dl.size()); !ok)
            {
                return std::unexpected(ok.error());
            }
        }
        else
        {
            const auto k_RHlit = bs.ReadBits(5);
            if (!k_RHlit)
            {
                return std::unexpected(k_RHlit.error());
            }
            const auto k_RHdist = bs.ReadBits(5);
            if (!k_RHdist)
            {
                return std::unexpected(k_RHdist.error());
            }
            const auto k_RHclen = bs.ReadBits(4);
            if (!k_RHclen)
            {
                return std::unexpected(k_RHclen.error());
            }
            const size_t k_Hlit = *k_RHlit + 257U;
            const size_t k_Hdist = *k_RHdist + 1U;
            const size_t k_Hclen = *k_RHclen + 4U;
            if (k_Hlit > 286 || k_Hdist > 30)
            {
                return RegError("PKG0007", "invalid dynamic Huffman header in archive");
            }
            std::array<uint8_t, 19> clLengths{};
            for (size_t i = 0; i < k_Hclen; ++i)
            {
                const auto k_B3 = bs.ReadBits(3);
                if (!k_B3)
                {
                    return std::unexpected(k_B3.error());
                }
                clLengths[k_ClenOrder[i]] = static_cast<uint8_t>(*k_B3);
            }
            HuffTable clTab;
            if (auto ok = clTab.Build(clLengths.data(), clLengths.size()); !ok)
            {
                return std::unexpected(ok.error());
            }
            std::vector<uint8_t> lengths(k_Hlit + k_Hdist, 0);
            for (size_t i = 0; i < k_Hlit + k_Hdist;)
            {
                const auto k_SymRes = clTab.Decode(bs);
                if (!k_SymRes)
                {
                    return std::unexpected(k_SymRes.error());
                }
                const uint16_t k_Sym = *k_SymRes;
                if (k_Sym < 16U)
                {
                    lengths[i++] = static_cast<uint8_t>(k_Sym);
                }
                else
                {
                    size_t rep = 0;
                    uint8_t val = 0;
                    if (k_Sym == 16U)
                    {
                        if (i == 0)
                        {
                            return RegError("PKG0007", "invalid Huffman repeat in archive");
                        }
                        val = lengths[i - 1];
                        const auto k_Ex = bs.ReadBits(2);
                        if (!k_Ex)
                        {
                            return std::unexpected(k_Ex.error());
                        }
                        rep = 3U + *k_Ex;
                    }
                    else if (k_Sym == 17U)
                    {
                        const auto k_Ex = bs.ReadBits(3);
                        if (!k_Ex)
                        {
                            return std::unexpected(k_Ex.error());
                        }
                        rep = 3U + *k_Ex;
                    }
                    else
                    {
                        const auto k_Ex = bs.ReadBits(7);
                        if (!k_Ex)
                        {
                            return std::unexpected(k_Ex.error());
                        }
                        rep = 11U + *k_Ex;
                    }
                    if (i + rep > lengths.size())
                    {
                        return RegError("PKG0007", "Huffman code length overflow in archive");
                    }
                    for (size_t r = 0; r < rep; ++r)
                    {
                        lengths[i++] = val;
                    }
                }
            }
            if (auto ok = litlenTab.Build(lengths.data(), k_Hlit); !ok)
            {
                return std::unexpected(ok.error());
            }
            if (auto ok = distTab.Build(lengths.data() + k_Hlit, k_Hdist); !ok)
            {
                return std::unexpected(ok.error());
            }
        }
        for (;;)
        {
            const auto k_SymRes = litlenTab.Decode(bs);
            if (!k_SymRes)
            {
                return std::unexpected(k_SymRes.error());
            }
            const uint16_t k_Sym = *k_SymRes;
            if (k_Sym < 256U)
            {
                if (out.size() + 1 > maxOut)
                {
                    return RegError("PKG0007", "archive uncompressed size exceeds 64 MiB limit");
                }
                out.push_back(static_cast<uint8_t>(k_Sym));
            }
            else if (k_Sym == 256U)
            {
                break;
            }
            else
            {
                const size_t k_Lidx = static_cast<size_t>(k_Sym) - 257U;
                if (k_Lidx >= k_LenBase.size())
                {
                    return RegError("PKG0007", "invalid length symbol in archive");
                }
                const auto k_Lex = bs.ReadBits(k_LenExtra[k_Lidx]);
                if (!k_Lex)
                {
                    return std::unexpected(k_Lex.error());
                }
                const size_t k_Length = k_LenBase[k_Lidx] + *k_Lex;
                const auto k_DsymRes = distTab.Decode(bs);
                if (!k_DsymRes)
                {
                    return std::unexpected(k_DsymRes.error());
                }
                const uint16_t k_Dsym = *k_DsymRes;
                if (k_Dsym >= k_DistBase.size())
                {
                    return RegError("PKG0007", "invalid distance symbol in archive");
                }
                const auto k_Dex = bs.ReadBits(k_DistExtra[k_Dsym]);
                if (!k_Dex)
                {
                    return std::unexpected(k_Dex.error());
                }
                const size_t k_Dist = k_DistBase[k_Dsym] + *k_Dex;
                if (k_Dist == 0 || k_Dist > out.size())
                {
                    return RegError("PKG0007", "invalid back-reference distance in archive");
                }
                if (out.size() + k_Length > maxOut)
                {
                    return RegError("PKG0007", "archive uncompressed size exceeds 64 MiB limit");
                }
                for (size_t k = 0; k < k_Length; ++k)
                {
                    out.push_back(out[out.size() - k_Dist]);
                }
            }
        }
    } while (bfinal == 0U);

    std::array<uint8_t, 8> trailer{};
    if (auto ok = bs.ReadBytes(trailer.data(), 8); !ok)
    {
        return std::unexpected(ok.error());
    }
    const uint32_t k_WantCrc = ReadLe32(trailer.data());
    const uint32_t k_WantSize = ReadLe32(trailer.data() + 4);
    const uint32_t k_GotCrc = Crc32Ieee(out.data(), out.size());
    const uint32_t k_GotSize = static_cast<uint32_t>(out.size() & 0xFFFFFFFFULL);
    if (k_WantCrc != k_GotCrc || k_WantSize != k_GotSize)
    {
        return RegError("PKG0007", "gzip CRC32/ISIZE mismatch in archive");
    }
    if (bs.m_BytePos != gz.size() || bs.m_BitCnt != 0)
    {
        return RegError("PKG0007", "trailing bytes after gzip trailer in archive");
    }
    return out;
}

auto GzipStoredDeterministic(const std::vector<uint8_t>& raw) -> std::vector<uint8_t>
{
    constexpr size_t k_WindowSize = 32768U;
    constexpr size_t k_WindowMask = k_WindowSize - 1U;
    constexpr size_t k_HashSize = 32768U;
    constexpr size_t k_HashMask = k_HashSize - 1U;
    constexpr uint32_t k_MinMatch = 3U;
    constexpr uint32_t k_MaxMatch = 258U;
    constexpr int k_MaxChain = 64;

    std::vector<uint8_t> gz;
    gz.reserve(raw.size() / 2U + 64U);
    // Deterministic RFC 1952 header: MTIME=0, XFL=0, OS=255 (unknown).
    gz.insert(gz.end(), {0x1FU, 0x8BU, 0x08U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xFFU});

    BitWriter bw{gz};
    // Single final fixed-Huffman DEFLATE block (RFC 1951: BFINAL=1, BTYPE=01 -> LSB-first 0b011 = 3).
    bw.WriteBits(0x03U, 3);

    const size_t k_Size = raw.size();
    if (k_Size > 0)
    {
        std::vector<int32_t> head(k_HashSize, -1);
        std::vector<int32_t> prev(k_WindowSize, -1);

        const auto k_Hash3 = [&](size_t p) -> size_t
        {
            const uint32_t k_A = raw[p];
            const uint32_t k_B = raw[p + 1U];
            const uint32_t k_C = raw[p + 2U];
            return static_cast<size_t>(((k_A << 10U) ^ (k_B << 5U) ^ k_C) & static_cast<uint32_t>(k_HashMask));
        };

        const auto k_InsertHash = [&](size_t p) -> int32_t
        {
            const size_t k_H = k_Hash3(p);
            const int32_t k_Old = head[k_H];
            prev[p & k_WindowMask] = k_Old;
            head[k_H] = static_cast<int32_t>(p);
            return k_Old;
        };

        const auto k_FindBest = [&](size_t p, int32_t cand, uint32_t& outDist) -> uint32_t
        {
            uint32_t bestLen = 0;
            const uint32_t k_MaxLen = static_cast<uint32_t>(std::min<size_t>(k_MaxMatch, k_Size - p));
            for (int steps = 0; cand >= 0 && steps < k_MaxChain; ++steps)
            {
                const size_t k_CandPos = static_cast<size_t>(cand);
                if (p - k_CandPos > k_WindowSize)
                {
                    break;
                }
                if (raw[k_CandPos + bestLen] == raw[p + bestLen] && raw[k_CandPos] == raw[p])
                {
                    uint32_t len = 1U;
                    while (len < k_MaxLen && raw[k_CandPos + len] == raw[p + len])
                    {
                        ++len;
                    }
                    if (len > bestLen)
                    {
                        bestLen = len;
                        outDist = static_cast<uint32_t>(p - k_CandPos);
                        if (bestLen == k_MaxLen)
                        {
                            break;
                        }
                    }
                }
                const int32_t k_Next = prev[k_CandPos & k_WindowMask];
                if (k_Next >= cand)
                {
                    break;
                }
                cand = k_Next;
            }
            return bestLen;
        };

        size_t pos = 0;
        while (pos < k_Size)
        {
            if (pos + k_MinMatch <= k_Size)
            {
                const int32_t k_Cand = k_InsertHash(pos);
                uint32_t bestDist = 0;
                uint32_t bestLen = k_FindBest(pos, k_Cand, bestDist);
                if (bestLen >= k_MinMatch)
                {
                    // Single-step lazy match check for better compression ratio.
                    if (bestLen < 64U && pos + 1U + k_MinMatch <= k_Size)
                    {
                        const int32_t k_NextCand = k_InsertHash(pos + 1U);
                        uint32_t nextDist = 0;
                        const uint32_t k_NextLen = k_FindBest(pos + 1U, k_NextCand, nextDist);
                        if (k_NextLen > bestLen)
                        {
                            EmitFixedLitLen(bw, raw[pos]);
                            ++pos;
                            bestLen = k_NextLen;
                            bestDist = nextDist;
                            EmitMatch(bw, bestLen, bestDist);
                            for (size_t s = 1; s < bestLen && pos + s + k_MinMatch <= k_Size; ++s)
                            {
                                (void)k_InsertHash(pos + s);
                            }
                            pos += bestLen;
                            continue;
                        }
                        EmitMatch(bw, bestLen, bestDist);
                        for (size_t s = 2; s < bestLen && pos + s + k_MinMatch <= k_Size; ++s)
                        {
                            (void)k_InsertHash(pos + s);
                        }
                        pos += bestLen;
                        continue;
                    }
                    EmitMatch(bw, bestLen, bestDist);
                    for (size_t s = 1; s < bestLen && pos + s + k_MinMatch <= k_Size; ++s)
                    {
                        (void)k_InsertHash(pos + s);
                    }
                    pos += bestLen;
                    continue;
                }
            }
            EmitFixedLitLen(bw, raw[pos]);
            ++pos;
        }
    }

    // End-of-block symbol (256).
    EmitFixedLitLen(bw, 256U);
    bw.Flush();

    WriteLe32(gz, Crc32Ieee(raw.data(), raw.size()));
    WriteLe32(gz, static_cast<uint32_t>(raw.size() & 0xFFFFFFFFULL));
    return gz;
}

} // namespace Agni::Project::RegistryInternal
