#include "package/registry/GzipCodec.hpp"

#include "package/registry/Common.hpp"
#include "package/Error.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <string>

namespace Agni::project::registry_internal {
namespace {

uint32_t crc32_ieee(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc >> 1U) ^ ((crc & 1U) ? 0xEDB88320u : 0U);
        }
    }
    return ~crc;
}

uint16_t read_le16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8U);
}

uint32_t read_le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8U) |
           (static_cast<uint32_t>(p[2]) << 16U) | (static_cast<uint32_t>(p[3]) << 24U);
}

} // namespace

void write_le16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFU));
    out.push_back(static_cast<uint8_t>((v >> 8U) & 0xFFU));
}

void write_le32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFU));
    out.push_back(static_cast<uint8_t>((v >> 8U) & 0xFFU));
    out.push_back(static_cast<uint8_t>((v >> 16U) & 0xFFU));
    out.push_back(static_cast<uint8_t>((v >> 24U) & 0xFFU));
}

void BitStream::ensure(int need) {
    while (bit_cnt < need && byte_pos < size) {
        bit_buf |= static_cast<uint64_t>(data[byte_pos++]) << static_cast<unsigned>(bit_cnt);
        bit_cnt += 8;
    }
}

std::expected<uint32_t, Error> BitStream::read_bits(int n) {
    if (n == 0) {
        return 0;
    }
    ensure(n);
    if (bit_cnt < n) {
        return reg_error("PKG0007", "truncated compressed archive stream");
    }
    const uint32_t v =
        static_cast<uint32_t>(bit_buf & ((uint64_t{1} << static_cast<unsigned>(n)) - 1U));
    bit_buf >>= static_cast<unsigned>(n);
    bit_cnt -= n;
    return v;
}

void BitStream::align_byte() {
    const int drop = bit_cnt & 7;
    bit_buf >>= static_cast<unsigned>(drop);
    bit_cnt -= drop;
}

std::expected<void, Error> BitStream::read_bytes(uint8_t* dst, size_t n) {
    align_byte();
    while (bit_cnt >= 8 && n > 0) {
        *dst++ = static_cast<uint8_t>(bit_buf & 0xFFU);
        bit_buf >>= 8U;
        bit_cnt -= 8;
        --n;
    }
    if (byte_pos + n > size) {
        return reg_error("PKG0007", "truncated compressed archive stream");
    }
    if (n > 0) {
        std::memcpy(dst, data + byte_pos, n);
        byte_pos += n;
    }
    return {};
}

std::expected<void, Error> HuffTable::build(const uint8_t* lengths, size_t num_syms) {
    counts.fill(0);
    for (size_t i = 0; i < num_syms; ++i) {
        if (lengths[i] > max_bits) {
            return reg_error("PKG0007", "invalid Huffman code length in archive");
        }
        if (lengths[i] > 0) {
            ++counts[lengths[i]];
        }
    }
    std::array<uint16_t, max_bits + 1> offsets{};
    int left = 1;
    uint16_t total = 0;
    for (int b = 1; b <= max_bits; ++b) {
        left <<= 1;
        left -= static_cast<int>(counts[static_cast<size_t>(b)]);
        if (left < 0) {
            return reg_error("PKG0007", "oversubscribed Huffman code table in archive");
        }
        offsets[static_cast<size_t>(b)] = total;
        total = static_cast<uint16_t>(total + counts[static_cast<size_t>(b)]);
    }
    symbols.assign(total, 0);
    for (size_t s = 0; s < num_syms; ++s) {
        const uint8_t len = lengths[s];
        if (len > 0) {
            symbols[offsets[len]++] = static_cast<uint16_t>(s);
        }
    }
    return {};
}

std::expected<uint16_t, Error> HuffTable::decode(BitStream& bs) const {
    int code = 0;
    int first = 0;
    int index = 0;
    for (int len = 1; len <= max_bits; ++len) {
        const auto bit = bs.read_bits(1);
        if (!bit) return std::unexpected(bit.error());
        code |= static_cast<int>(*bit);
        const int count = counts[static_cast<size_t>(len)];
        if (code - count < first) {
            return symbols[static_cast<size_t>(index) +
                           (static_cast<size_t>(code) - static_cast<size_t>(first))];
        }
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return reg_error("PKG0007", "invalid Huffman symbol in archive");
}

std::expected<std::vector<uint8_t>, Error> gunzip_bounded(const std::vector<uint8_t>& gz,
                                                          size_t max_out) {
    if (gz.size() < 18 || gz[0] != 0x1FU || gz[1] != 0x8BU || gz[2] != 0x08U) {
        return reg_error("PKG0007", "archive is not a valid gzip stream");
    }
    const uint8_t flg = gz[3];
    if ((flg & 0xE0U) != 0) {
        return reg_error("PKG0007", "gzip header uses unsupported reserved flags");
    }
    size_t pos = 10;
    if ((flg & 0x04U) != 0) { // FEXTRA
        if (pos + 2 > gz.size()) {
            return reg_error("PKG0007", "truncated gzip header");
        }
        const uint16_t xlen = read_le16(gz.data() + pos);
        pos += 2U + xlen;
    }
    if ((flg & 0x08U) != 0) { // FNAME
        while (pos < gz.size() && gz[pos] != 0) {
            ++pos;
        }
        ++pos;
    }
    if ((flg & 0x10U) != 0) { // FCOMMENT
        while (pos < gz.size() && gz[pos] != 0) {
            ++pos;
        }
        ++pos;
    }
    if ((flg & 0x02U) != 0) { // FHCRC
        pos += 2;
    }
    if (pos + 8 > gz.size()) {
        return reg_error("PKG0007", "truncated gzip header");
    }

    BitStream bs{gz.data(), gz.size(), pos, 0, 0};
    std::vector<uint8_t> out;

    static constexpr std::array<uint16_t, 29> len_base{3,  4,  5,  6,   7,   8,   9,   10,  11, 13,
                                                       15, 17, 19, 23,  27,  31,  35,  43,  51, 59,
                                                       67, 83, 99, 115, 131, 163, 195, 227, 258};
    static constexpr std::array<uint8_t, 29> len_extra{0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                                       2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static constexpr std::array<uint16_t, 30> dist_base{
        1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
        193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static constexpr std::array<uint8_t, 30> dist_extra{0, 0, 0,  0,  1,  1,  2,  2,  3,  3,
                                                        4, 4, 5,  5,  6,  6,  7,  7,  8,  8,
                                                        9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    static constexpr std::array<uint8_t, 19> clen_order{16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                                        11, 4,  12, 3, 13, 2, 14, 1, 15};

    uint32_t bfinal = 0;
    do {
        const auto bf = bs.read_bits(1);
        if (!bf) return std::unexpected(bf.error());
        bfinal = *bf;
        const auto bt = bs.read_bits(2);
        if (!bt) return std::unexpected(bt.error());
        const uint32_t btype = *bt;
        if (btype == 3U) {
            return reg_error("PKG0007", "invalid deflate block type in archive");
        }
        if (btype == 0U) {
            std::array<uint8_t, 4> hdr{};
            if (auto ok = bs.read_bytes(hdr.data(), 4); !ok) return std::unexpected(ok.error());
            const uint16_t len = read_le16(hdr.data());
            const uint16_t nlen = read_le16(hdr.data() + 2);
            if (static_cast<uint16_t>(len ^ 0xFFFFU) != nlen) {
                return reg_error("PKG0007", "corrupt uncompressed block length in archive");
            }
            if (out.size() + len > max_out) {
                return reg_error("PKG0007", "archive uncompressed size exceeds 64 MiB limit");
            }
            const size_t old = out.size();
            out.resize(old + len);
            if (len > 0) {
                if (auto ok = bs.read_bytes(out.data() + old, len); !ok) {
                    return std::unexpected(ok.error());
                }
            }
            continue;
        }
        HuffTable litlen_tab, dist_tab;
        if (btype == 1U) {
            std::array<uint8_t, 288> ll{};
            for (int i = 0; i <= 143; ++i) {
                ll[static_cast<size_t>(i)] = 8;
            }
            for (int i = 144; i <= 255; ++i) {
                ll[static_cast<size_t>(i)] = 9;
            }
            for (int i = 256; i <= 279; ++i) {
                ll[static_cast<size_t>(i)] = 7;
            }
            for (int i = 280; i <= 287; ++i) {
                ll[static_cast<size_t>(i)] = 8;
            }
            if (auto ok = litlen_tab.build(ll.data(), ll.size()); !ok) {
                return std::unexpected(ok.error());
            }
            std::array<uint8_t, 32> dl{};
            dl.fill(5);
            if (auto ok = dist_tab.build(dl.data(), dl.size()); !ok) {
                return std::unexpected(ok.error());
            }
        } else {
            const auto r_hlit = bs.read_bits(5);
            if (!r_hlit) return std::unexpected(r_hlit.error());
            const auto r_hdist = bs.read_bits(5);
            if (!r_hdist) return std::unexpected(r_hdist.error());
            const auto r_hclen = bs.read_bits(4);
            if (!r_hclen) return std::unexpected(r_hclen.error());
            const size_t hlit = *r_hlit + 257U;
            const size_t hdist = *r_hdist + 1U;
            const size_t hclen = *r_hclen + 4U;
            if (hlit > 286 || hdist > 30) {
                return reg_error("PKG0007", "invalid dynamic Huffman header in archive");
            }
            std::array<uint8_t, 19> cl_lengths{};
            for (size_t i = 0; i < hclen; ++i) {
                const auto b3 = bs.read_bits(3);
                if (!b3) return std::unexpected(b3.error());
                cl_lengths[clen_order[i]] = static_cast<uint8_t>(*b3);
            }
            HuffTable cl_tab;
            if (auto ok = cl_tab.build(cl_lengths.data(), cl_lengths.size()); !ok) {
                return std::unexpected(ok.error());
            }
            std::vector<uint8_t> lengths(hlit + hdist, 0);
            for (size_t i = 0; i < hlit + hdist;) {
                const auto sym_res = cl_tab.decode(bs);
                if (!sym_res) return std::unexpected(sym_res.error());
                const uint16_t sym = *sym_res;
                if (sym < 16U) {
                    lengths[i++] = static_cast<uint8_t>(sym);
                } else {
                    size_t rep = 0;
                    uint8_t val = 0;
                    if (sym == 16U) {
                        if (i == 0) {
                            return reg_error("PKG0007", "invalid Huffman repeat in archive");
                        }
                        val = lengths[i - 1];
                        const auto ex = bs.read_bits(2);
                        if (!ex) return std::unexpected(ex.error());
                        rep = 3U + *ex;
                    } else if (sym == 17U) {
                        const auto ex = bs.read_bits(3);
                        if (!ex) return std::unexpected(ex.error());
                        rep = 3U + *ex;
                    } else {
                        const auto ex = bs.read_bits(7);
                        if (!ex) return std::unexpected(ex.error());
                        rep = 11U + *ex;
                    }
                    if (i + rep > lengths.size()) {
                        return reg_error("PKG0007", "Huffman code length overflow in archive");
                    }
                    for (size_t r = 0; r < rep; ++r) {
                        lengths[i++] = val;
                    }
                }
            }
            if (auto ok = litlen_tab.build(lengths.data(), hlit); !ok) {
                return std::unexpected(ok.error());
            }
            if (auto ok = dist_tab.build(lengths.data() + hlit, hdist); !ok) {
                return std::unexpected(ok.error());
            }
        }
        for (;;) {
            const auto sym_res = litlen_tab.decode(bs);
            if (!sym_res) return std::unexpected(sym_res.error());
            const uint16_t sym = *sym_res;
            if (sym < 256U) {
                if (out.size() + 1 > max_out) {
                    return reg_error("PKG0007", "archive uncompressed size exceeds 64 MiB limit");
                }
                out.push_back(static_cast<uint8_t>(sym));
            } else if (sym == 256U) {
                break;
            } else {
                const size_t lidx = static_cast<size_t>(sym) - 257U;
                if (lidx >= len_base.size()) {
                    return reg_error("PKG0007", "invalid length symbol in archive");
                }
                const auto lex = bs.read_bits(len_extra[lidx]);
                if (!lex) return std::unexpected(lex.error());
                const size_t length = len_base[lidx] + *lex;
                const auto dsym_res = dist_tab.decode(bs);
                if (!dsym_res) return std::unexpected(dsym_res.error());
                const uint16_t dsym = *dsym_res;
                if (dsym >= dist_base.size()) {
                    return reg_error("PKG0007", "invalid distance symbol in archive");
                }
                const auto dex = bs.read_bits(dist_extra[dsym]);
                if (!dex) return std::unexpected(dex.error());
                const size_t dist = dist_base[dsym] + *dex;
                if (dist == 0 || dist > out.size()) {
                    return reg_error("PKG0007", "invalid back-reference distance in archive");
                }
                if (out.size() + length > max_out) {
                    return reg_error("PKG0007", "archive uncompressed size exceeds 64 MiB limit");
                }
                for (size_t k = 0; k < length; ++k) {
                    out.push_back(out[out.size() - dist]);
                }
            }
        }
    } while (bfinal == 0U);

    std::array<uint8_t, 8> trailer{};
    if (auto ok = bs.read_bytes(trailer.data(), 8); !ok) return std::unexpected(ok.error());
    const uint32_t want_crc = read_le32(trailer.data());
    const uint32_t want_size = read_le32(trailer.data() + 4);
    const uint32_t got_crc = crc32_ieee(out.data(), out.size());
    const uint32_t got_size = static_cast<uint32_t>(out.size() & 0xFFFFFFFFULL);
    if (want_crc != got_crc || want_size != got_size) {
        return reg_error("PKG0007", "gzip CRC32/ISIZE mismatch in archive");
    }
    if (bs.byte_pos != gz.size() || bs.bit_cnt != 0) {
        return reg_error("PKG0007", "trailing bytes after gzip trailer in archive");
    }
    return out;
}

std::vector<uint8_t> gzip_stored_deterministic(const std::vector<uint8_t>& raw) {
    std::vector<uint8_t> gz;
    gz.reserve(raw.size() + 64 + (raw.size() / 65535 + 1) * 5);
    // Deterministic RFC 1952 header: MTIME=0, XFL=0, OS=3 (Unix).
    gz.insert(gz.end(), {0x1FU, 0x8BU, 0x08U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x03U});
    size_t pos = 0;
    do {
        const size_t rem = raw.size() - pos;
        const uint16_t chunk = static_cast<uint16_t>(std::min<size_t>(rem, 65535U));
        const uint8_t bfinal = (pos + chunk == raw.size()) ? 0x01U : 0x00U;
        gz.push_back(bfinal);
        write_le16(gz, chunk);
        write_le16(gz, static_cast<uint16_t>(~chunk));
        if (chunk > 0) {
            gz.insert(gz.end(), raw.begin() + static_cast<std::ptrdiff_t>(pos),
                      raw.begin() + static_cast<std::ptrdiff_t>(pos + chunk));
        }
        pos += chunk;
    } while (pos < raw.size());
    write_le32(gz, crc32_ieee(raw.data(), raw.size()));
    write_le32(gz, static_cast<uint32_t>(raw.size() & 0xFFFFFFFFULL));
    return gz;
}

} // namespace Agni::project::registry_internal
