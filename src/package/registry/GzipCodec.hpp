#ifndef AGNI_SRC_PACKAGE_REGISTRY_GZIP_CODEC_HPP_
#define AGNI_SRC_PACKAGE_REGISTRY_GZIP_CODEC_HPP_

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <vector>

#include "package/Error.hpp"

namespace Agni::project::registry_internal {

// ---------- CRC32 + RFC 1951 Inflate + RFC 1952 Gzip ----------

void write_le16(std::vector<uint8_t>& out, uint16_t v);
void write_le32(std::vector<uint8_t>& out, uint32_t v);

struct BitStream {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t byte_pos = 0;
    uint64_t bit_buf = 0;
    int bit_cnt = 0;

    void ensure(int need);
    [[nodiscard]] std::expected<uint32_t, Error> read_bits(int n);
    void align_byte();
    [[nodiscard]] std::expected<void, Error> read_bytes(uint8_t* dst, size_t n);
};

struct HuffTable {
    static constexpr int max_bits = 15;
    std::array<uint16_t, max_bits + 1> counts{};
    std::vector<uint16_t> symbols;

    [[nodiscard]] std::expected<void, Error> build(const uint8_t* lengths, size_t num_syms);
    [[nodiscard]] std::expected<uint16_t, Error> decode(BitStream& bs) const;
};

[[nodiscard]] std::expected<std::vector<uint8_t>, Error> gunzip_bounded(
    const std::vector<uint8_t>& gz, size_t max_out);
std::vector<uint8_t> gzip_stored_deterministic(const std::vector<uint8_t>& raw);

} // namespace Agni::project::registry_internal

#endif // AGNI_SRC_PACKAGE_REGISTRY_GZIP_CODEC_HPP_
