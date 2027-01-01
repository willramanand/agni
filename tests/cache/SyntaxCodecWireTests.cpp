#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>

#include "cache/snapshot/SyntaxCodec.hpp"
#include "cache/snapshot/SyntaxReaderInternal.hpp"
#include "cache/snapshot/SyntaxTraits.hpp"
#include "language/LangItems.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"

namespace
{
static_assert(Agni::k_AstCodecVersion == 8);

// Captured from the version 8 Agni writer (AGNA01 magic + agni-ast-codec-blake3-v1).
// Decoding this record independently of the current encoder guards field order and framing.
constexpr unsigned char k_Version8[] = {
    0x41, 0x47, 0x4e, 0x41, 0x30, 0x31, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x69, 0x00,
    0x00, 0x00, 0x93, 0xf1, 0x9d, 0x81, 0x2e, 0x11, 0xf2, 0x10, 0x7a, 0xa3, 0x86, 0x04, 0x47, 0x47, 0x49, 0xf8,
    0x39, 0xc1, 0x0a, 0xff, 0x92, 0x69, 0xd5, 0x25, 0xb6, 0x91, 0xd4, 0xe8, 0x99, 0xd1, 0x22, 0x26, 0x04, 0x07,
    0x66, 0x69, 0x78, 0x74, 0x75, 0x72, 0x65, 0x06, 0x61, 0x6e, 0x73, 0x77, 0x65, 0x72, 0x00, 0x03, 0x69, 0x33,
    0x32, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x02, 0x00, 0x00, 0x02, 0x02, 0x02, 0x00, 0x00, 0x00,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0b, 0x18, 0x04, 0x00, 0x08, 0x4d, 0x00,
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
    std::string wireStorage(sizeof k_Version8, '\0');
    std::memcpy(wireStorage.data(), k_Version8, sizeof k_Version8);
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

void AppendVarUint(std::string& out, uint64_t v)
{
    while (v >= 0x80u)
    {
        out.push_back(static_cast<char>((v & 0x7Fu) | 0x80u));
        v >>= 7u;
    }
    out.push_back(static_cast<char>(v));
}

auto CheckDecodedStringBudget() -> bool
{
    std::string buf;
    AppendVarUint(buf, 0);
    AppendVarUint(buf, 0);
    AppendVarUint(buf, 0);
    Agni::SyntaxCodecInternal::CodecReader reader(buf.data(), buf.size(), SIZE_MAX);
    reader.m_Strings = {"abcdefgh"};
    reader.m_MaxDecodedStringBytes = 20;
    const std::string k_First = reader.ReadString();
    const std::string k_Second = reader.ReadString();
    if (!Require(!reader.m_Failed && k_First == "abcdefgh" && k_Second == "abcdefgh" &&
                     reader.m_DecodedStringBytes == 16,
                 "string budget allowed initial reads"))
    {
        return false;
    }
    const std::string k_Third = reader.ReadString();
    return Require(reader.m_Failed && k_Third.empty() && reader.m_DecodedStringBytes == 16,
                   "string budget rejected repeated allocation");
}

auto CheckLiteralRoleAndFixed() -> bool
{
    const auto k_DecodeTraits = [](uint64_t packed, Agni::Type& out) -> bool
    {
        std::string buf;
        const unsigned k_Flags = 1u << 11u;
        buf.push_back(static_cast<char>(k_Flags & 0xFFu));
        buf.push_back(static_cast<char>((k_Flags >> 8u) & 0xFFu));
        AppendVarUint(buf, 0);
        AppendVarUint(buf, packed);
        Agni::SyntaxCodecInternal::CodecReader reader(buf.data(), buf.size(), SIZE_MAX);
        reader.m_Strings = {"i32"};
        reader.m_TypeNames.resize(1);
        Agni::SyntaxCodecInternal::AstDecoder dec{reader};
        dec.ReadType(out);
        return !reader.m_Failed;
    };
    for (const bool k_Fixed : {false, true})
    {
        for (const Agni::LiteralRole k_Role :
             {Agni::LiteralRole::None, Agni::LiteralRole::Text, Agni::LiteralRole::CText, Agni::LiteralRole::WText})
        {
            Agni::TypeTraits traits;
            traits.m_Literal = k_Role;
            traits.m_Fixed = k_Fixed;
            const uint32_t k_Packed = Agni::SyntaxCodecInternal::PackTraits(traits);
            Agni::Type got;
            if (!Require(k_DecodeTraits(k_Packed, got) && got.m_Traits && got.m_Traits->m_Literal == k_Role &&
                             got.m_Traits->m_Fixed == k_Fixed,
                         "valid literal role with fixed bit round-trip"))
            {
                return false;
            }
        }
        Agni::Type badRole;
        const uint64_t k_BadRoleBits = (uint64_t{4} << 20u) | (k_Fixed ? (uint64_t{1} << 24u) : uint64_t{0});
        if (!Require(!k_DecodeTraits(k_BadRoleBits, badRole), "invalid literal role rejected"))
        {
            return false;
        }
    }
    Agni::Type reserved;
    return Require(!k_DecodeTraits(uint64_t{1} << 25u, reserved), "reserved trait bit rejected");
}
} // namespace

auto main() -> int
{
    return (CheckWireFormat() && CheckDecodedStringBudget() && CheckLiteralRoleAndFixed()) ? 0 : 1;
}
