#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <utility>

#include "base/Digest.hpp"
#include "cache/snapshot/SyntaxReaderInternal.hpp"
#include "cache/snapshot/SyntaxCodec.hpp"
#include "model/Arena.hpp"
#include "model/LanguageMode.hpp"
#include "model/Module.hpp"

namespace Agni
{

namespace
{

auto ReadU32LeRaw(const char* p) noexcept -> uint32_t
{
    return static_cast<uint32_t>(static_cast<unsigned char>(p[0])) |
           (static_cast<uint32_t>(static_cast<unsigned char>(p[1])) << 8u) |
           (static_cast<uint32_t>(static_cast<unsigned char>(p[2])) << 16u) |
           (static_cast<uint32_t>(static_cast<unsigned char>(p[3])) << 24u);
}

auto CtDigestEqual(const uint8_t* a, const Digest& b) noexcept -> bool
{
    uint8_t diff = 0;
    for (size_t i = 0; i < b.size(); ++i)
    {
        diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    }
    return diff == 0;
}

} // namespace

auto DecodeModuleAst(std::string_view bytes, size_t sourceSize, Module& out) -> bool
{
    out = Module{};
    if (bytes.size() < k_AstCodecHeaderBytes)
    {
        return false;
    }
    if (std::memcmp(bytes.data(), k_AstCodecMagic, sizeof(k_AstCodecMagic)) != 0)
    {
        return false;
    }
    const uint32_t k_Version = ReadU32LeRaw(bytes.data() + 8);
    const uint32_t k_Flags = ReadU32LeRaw(bytes.data() + 12);
    const uint32_t k_PayloadBytes = ReadU32LeRaw(bytes.data() + 16);
    if (k_Version != k_AstCodecVersion || (k_Flags & ~k_AstCodecKnownFlags) != 0 ||
        k_PayloadBytes > k_AstCodecMaxBytes ||
        bytes.size() != k_AstCodecHeaderBytes + static_cast<size_t>(k_PayloadBytes))
    {
        return false;
    }

    const std::string_view k_Prefix = bytes.substr(0, k_AstCodecPrefixBytes);
    const std::string_view k_Payload(bytes.data() + k_AstCodecHeaderBytes, k_PayloadBytes);
    const Digest k_Expected = AstCodecChecksum(k_Prefix, k_Payload);
    Digest actual{};
    std::memcpy(actual.data(), bytes.data() + k_AstCodecPrefixBytes, actual.size());
    if (!CtDigestEqual(actual.data(), k_Expected))
    {
        return false;
    }

    SyntaxCodecInternal::CodecReader reader(k_Payload.data(), k_Payload.size(), sourceSize);
    if (!reader.ReadStringTable())
    {
        return false;
    }

    Module decoded;
    EnsureArena(decoded);
    {
        const AstArenaScope k_Scope(decoded.m_Arena.get());
        SyntaxCodecInternal::AstDecoder dec{reader};
        dec.ReadModule(decoded);
    }
    if (reader.m_Failed || reader.Remaining() != 0)
    {
        return false;
    }
    decoded.m_LanguageMode = (k_Flags & k_AstCodecFlagBeta2026) != 0 ? LanguageMode::Beta2026 : LanguageMode::Legacy;
    out = std::move(decoded);
    return true;
}

} // namespace Agni
