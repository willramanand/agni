#ifndef AGNI_SRC_PACKAGE_REGISTRY_GZIP_CODEC_HPP_
#define AGNI_SRC_PACKAGE_REGISTRY_GZIP_CODEC_HPP_

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <vector>

#include "package/Error.hpp"

namespace Agni::Project::RegistryInternal
{

// ---------- CRC32 + RFC 1951 Inflate + RFC 1952 Gzip ----------

void WriteLe16(std::vector<uint8_t>& out, uint16_t v);
void WriteLe32(std::vector<uint8_t>& out, uint32_t v);

struct BitStream
{
    const uint8_t* m_Data = nullptr;
    size_t m_Size = 0;
    size_t m_BytePos = 0;
    uint64_t m_BitBuf = 0;
    int m_BitCnt = 0;

    void Ensure(int need);
    [[nodiscard]]
    auto ReadBits(int n) -> std::expected<uint32_t, Error>;
    void AlignByte();
    [[nodiscard]]
    auto ReadBytes(uint8_t* dst, size_t n) -> std::expected<void, Error>;
};

struct HuffTable
{
    static constexpr int k_MaxBits = 15;
    std::array<uint16_t, k_MaxBits + 1> m_Counts{};
    std::vector<uint16_t> m_Symbols;

    [[nodiscard]]
    auto Build(const uint8_t* lengths, size_t numSyms) -> std::expected<void, Error>;
    [[nodiscard]]
    auto Decode(BitStream& bs) const -> std::expected<uint16_t, Error>;
};

[[nodiscard]]
auto GunzipBounded(const std::vector<uint8_t>& gz, size_t maxOut) -> std::expected<std::vector<uint8_t>, Error>;
auto GzipStoredDeterministic(const std::vector<uint8_t>& raw) -> std::vector<uint8_t>;

} // namespace Agni::Project::RegistryInternal

#endif // AGNI_SRC_PACKAGE_REGISTRY_GZIP_CODEC_HPP_
