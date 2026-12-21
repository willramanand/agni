#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>

#include "cache/snapshot/SyntaxCodec.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"

namespace
{
static_assert(Agni::k_AstCodecVersion == 6);

// Captured from the version 6 Agni writer (AGNA01 magic + agni-ast-codec-blake3-v1).
// Decoding this record independently of the current encoder guards field order and framing.
constexpr unsigned char k_Version6[] = {
    0x41, 0x47, 0x4e, 0x41, 0x30, 0x31, 0x00, 0x00, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x69, 0x00,
    0x00, 0x00, 0x16, 0x3b, 0x6c, 0xf9, 0x1e, 0x6b, 0xe7, 0xb6, 0x18, 0x73, 0x51, 0x4c, 0x5b, 0x03, 0x35, 0x2d,
    0x7e, 0xe6, 0x1a, 0xb8, 0x3b, 0x6a, 0x89, 0x5d, 0xe7, 0x76, 0xaa, 0x4b, 0x78, 0x10, 0xae, 0x1a, 0x04, 0x07,
    0x66, 0x69, 0x78, 0x74, 0x75, 0x72, 0x65, 0x06, 0x61, 0x6e, 0x73, 0x77, 0x65, 0x72, 0x00, 0x03, 0x69, 0x33,
    0x32, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x02, 0x00, 0x00, 0x02, 0x02, 0x02, 0x00, 0x00, 0x00,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0b, 0x18, 0x04, 0x00, 0x08, 0x4b, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

auto Require(bool ok, const char* message) -> bool
{
    if (!ok)
    {
        std::fprintf(stderr, "%s\n", message);
        return false;
    }
    return true;
}

auto CheckWireFormat() -> bool
{
    std::string wireStorage(sizeof k_Version6, '\0');
    std::memcpy(wireStorage.data(), k_Version6, sizeof k_Version6);
    const std::string_view k_Wire(wireStorage);
    Agni::Module decoded;
    if (!Require(Agni::DecodeModuleAst(k_Wire, 24, decoded), "existing syntax record"))
    {
        return false;
    }
    if (!Require(decoded.m_Name == "fixture" && decoded.m_Functions.size() == 1 &&
                     decoded.m_Functions.front().m_Name == "answer" && decoded.m_Functions.front().m_PublicSymbol &&
                     decoded.m_Functions.front().m_Span.m_Start == 11 &&
                     decoded.m_Functions.front().m_Span.m_End == 24 &&
                     decoded.m_Functions.front().m_Result.m_Name == "i32",
                 "decoded module fields"))
    {
        return false;
    }

    Agni::Module module;
    module.m_Name = "fixture";
    auto& fn = module.m_Functions.emplace_back();
    fn.m_Name = "answer";
    fn.m_PublicSymbol = true;
    fn.m_Span = {11, 24};
    fn.m_Result = Agni::Type{"i32"};
    const auto k_Encoded = Agni::EncodeModuleAst(module);
    if (!Require(k_Encoded && k_Encoded->m_Bytes == k_Wire && k_Encoded->m_NodeCount == 1 &&
                     k_Encoded->m_StringCount == 4,
                 "syntax record changed"))
    {
        return false;
    }

    for (size_t end = 0; end < k_Wire.size(); ++end)
    {
        if (!Require(!Agni::DecodeModuleAst(k_Wire.substr(0, end), 24, decoded), "truncated syntax record"))
        {
            return false;
        }
    }
    if (!Require(!Agni::DecodeModuleAst(k_Wire, 23, decoded), "span beyond source"))
    {
        return false;
    }
    return Require(!Agni::DecodeModuleAst(std::string(k_Wire) + "!", 24, decoded), "trailing syntax bytes");
}
} // namespace

auto main() -> int
{
    return CheckWireFormat() ? 0 : 1;
}
