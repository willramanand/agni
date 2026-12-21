#include "cache/StdlibFormat.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/StdlibCount.hpp"

namespace Agni
{

using CacheInternal::ParseU64;
namespace
{

constexpr std::string_view k_ObjMetaHeader = "agni-std-obj-1\n";
constexpr std::string_view k_ObjMetaMacDomain = "agni-std-obj-mac-1\n";
constexpr std::string_view k_CalleesHeader = "agni-std-callees-1\n";
constexpr std::string_view k_CalleesMacDomain = "agni-std-callees-mac-1\n";
constexpr size_t k_HexSize = 2 * k_HashSize;

auto ParseHex64(std::string_view text) -> std::optional<Digest>
{
    if (text.size() != k_HexSize)
    {
        return std::nullopt;
    }
    Digest out{};
    for (size_t i = 0; i < k_HashSize; ++i)
    {
        unsigned val = 0;
        for (size_t j = 0; j < 2; ++j)
        {
            const char k_C = text[2 * i + j];
            unsigned nib = 0;
            if (k_C >= '0' && k_C <= '9')
            {
                nib = static_cast<unsigned>(k_C - '0');
            }
            else if (k_C >= 'a' && k_C <= 'f')
            {
                nib = static_cast<unsigned>(k_C - 'a' + 10);
            }
            else
            {
                return std::nullopt;
            }
            val = (val << 4U) | nib;
        }
        out[i] = static_cast<unsigned char>(val);
    }
    return out;
}

auto NextLine(std::string_view& rest) -> std::optional<std::string_view>
{
    const auto k_Nl = rest.find('\n');
    if (k_Nl == std::string_view::npos)
    {
        return std::nullopt;
    }
    const auto k_Line = rest.substr(0, k_Nl);
    rest.remove_prefix(k_Nl + 1);
    return k_Line;
}

auto ObjMetaMac(const Digest& secret, std::string_view body) -> Digest
{
    Hasher h(secret);
    h.Update(k_ObjMetaMacDomain).Update(body);
    return h.GetDigest();
}

auto CalleesMac(const Digest& secret, std::string_view body) -> Digest
{
    Hasher h(secret);
    h.Update(k_CalleesMacDomain).Update(body);
    return h.GetDigest();
}

} // namespace

auto FormatStdObjectMeta(const Digest& secret, const StdObjectMeta& meta) -> std::string
{
    const std::string k_Body = "size " + std::to_string(meta.m_Size) + "\nblake3 " + ToHex(meta.m_Blake3) + '\n';
    return std::string(k_ObjMetaHeader) + "mac " + ToHex(ObjMetaMac(secret, k_Body)) + '\n' + k_Body;
}

auto ParseStdObjectMeta(const Digest& secret, std::string_view bytes) -> std::optional<StdObjectMeta>
{
    if (bytes.size() > k_StdCacheMaxMetaBytes || !bytes.starts_with(k_ObjMetaHeader))
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_ObjMetaHeader.size());
    constexpr std::string_view k_MacTag = "mac ";
    if (bytes.size() < k_MacTag.size() + k_HexSize + 1 || !bytes.starts_with(k_MacTag) ||
        bytes[k_MacTag.size() + k_HexSize] != '\n')
    {
        return std::nullopt;
    }
    const auto k_RecordedMac = ParseHex64(bytes.substr(k_MacTag.size(), k_HexSize));
    if (!k_RecordedMac)
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_MacTag.size() + k_HexSize + 1);
    if (!DigestEqual(*k_RecordedMac, ObjMetaMac(secret, bytes)))
    {
        return std::nullopt;
    }
    const auto k_SizeLine = NextLine(bytes);
    const auto k_HashLine = NextLine(bytes);
    if (!k_SizeLine || !k_HashLine || !bytes.empty() || !k_SizeLine->starts_with("size ") ||
        !k_HashLine->starts_with("blake3 "))
    {
        return std::nullopt;
    }
    const auto k_Size = ParseU64(k_SizeLine->substr(5), k_StdCacheMaxObjBytes);
    const auto k_Blake3 = ParseHex64(k_HashLine->substr(7));
    if (!k_Size || !k_Blake3)
    {
        return std::nullopt;
    }
    return StdObjectMeta{*k_Size, *k_Blake3};
}

auto FormatStdCallees(const Digest& secret, const std::vector<std::string>& callees) -> std::string
{
    std::string body = "count " + std::to_string(callees.size()) + '\n';
    for (const auto& name : callees)
    {
        body += "fn ";
        body += name;
        body += '\n';
    }
    return std::string(k_CalleesHeader) + "mac " + ToHex(CalleesMac(secret, body)) + '\n' + body;
}

auto ParseStdCallees(const Digest& secret, std::string_view bytes, size_t maxBytes)
    -> std::optional<std::vector<std::string>>
{
    const size_t k_Limit = std::min(maxBytes, k_StdCacheMaxCalleesBytes);
    if (bytes.size() > k_Limit || !bytes.starts_with(k_CalleesHeader))
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_CalleesHeader.size());
    constexpr std::string_view k_MacTag = "mac ";
    if (bytes.size() < k_MacTag.size() + k_HexSize + 1 || !bytes.starts_with(k_MacTag) ||
        bytes[k_MacTag.size() + k_HexSize] != '\n')
    {
        return std::nullopt;
    }
    const auto k_RecordedMac = ParseHex64(bytes.substr(k_MacTag.size(), k_HexSize));
    if (!k_RecordedMac)
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_MacTag.size() + k_HexSize + 1);
    if (!DigestEqual(*k_RecordedMac, CalleesMac(secret, bytes)))
    {
        return std::nullopt;
    }
    const auto k_CountLine = NextLine(bytes);
    if (!k_CountLine || !k_CountLine->starts_with("count "))
    {
        return std::nullopt;
    }
    // Every `fn <name>\n` line is at least 5 bytes ("fn x\n"); bound before
    // reserving.
    const auto k_Count = ParseU64(k_CountLine->substr(6), bytes.size() / 5);
    if (!k_Count)
    {
        return std::nullopt;
    }
    std::vector<std::string> out;
    out.reserve(static_cast<size_t>(*k_Count));
    for (uint64_t i = 0; i < *k_Count; ++i)
    {
        const auto k_Line = NextLine(bytes);
        if (!k_Line || !k_Line->starts_with("fn ") || k_Line->size() == 3)
        {
            return std::nullopt;
        }
        const auto k_Name = k_Line->substr(3);
        if (!out.empty() && !(out.back() < k_Name))
        {
            return std::nullopt;
        }
        out.emplace_back(k_Name);
    }
    if (!bytes.empty())
    {
        return std::nullopt;
    }
    return out;
}

} // namespace Agni
