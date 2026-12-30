#include <cstdint>
#include <optional>
#include <string>

#include "base/Digest.hpp"
#include "cache/snapshot/SyntaxWriterInternal.hpp"
#include "cache/snapshot/SyntaxCodec.hpp"
#include "model/LanguageMode.hpp"
#include "model/Module.hpp"

namespace Agni
{

auto EncodeModuleAst(const Module& module) -> std::optional<EncodedModuleAst>
{
    SyntaxCodecInternal::CodecWriter writer;
    SyntaxCodecInternal::AstEncoder enc{writer};
    enc.WriteModule(module);
    auto payload = writer.BuildPayload();
    if (!payload)
    {
        return std::nullopt;
    }

    std::string prefix;
    prefix.reserve(k_AstCodecPrefixBytes);
    prefix.append(k_AstCodecMagic, sizeof(k_AstCodecMagic));
    const uint32_t k_Flags = module.m_LanguageMode == LanguageMode::Beta2026 ? k_AstCodecFlagBeta2026 : 0u;
    SyntaxCodecInternal::AppendU32Le(prefix, k_AstCodecVersion);
    SyntaxCodecInternal::AppendU32Le(prefix, k_Flags);
    SyntaxCodecInternal::AppendU32Le(prefix, static_cast<uint32_t>(payload->size()));

    const Digest k_Csum = AstCodecChecksum(prefix, *payload);

    EncodedModuleAst out;
    out.m_NodeCount = writer.m_NodeCount;
    out.m_StringCount = writer.m_Strings.size();
    out.m_Bytes.reserve(k_AstCodecHeaderBytes + payload->size());
    out.m_Bytes.append(prefix);
    for (const uint8_t k_Byte : k_Csum)
    {
        out.m_Bytes.push_back(static_cast<char>(k_Byte));
    }
    out.m_Bytes.append(*payload);
    return out;
}

} // namespace Agni
