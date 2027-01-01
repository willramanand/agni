#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/Products.hpp"
#include "link/CacheFiles.hpp"
#include "link/DevDeps.hpp"
#include "link/ParseDecimal.hpp"
#include "link/SortUnique.hpp"
#include "link/StdBundle.hpp"

namespace Agni
{

namespace
{
constexpr std::string_view k_StdBundleMetaHeader = "agni-std-bundle-meta-2\n";
constexpr std::size_t k_HexSize = k_HashSize * 2;
constexpr std::size_t k_MaxBundleMetaKeyBytes = 128;

auto IsValidBundleMetaKey(std::string_view key) -> bool
{
    if (key.empty() || key.size() > k_MaxBundleMetaKeyBytes)
    {
        return false;
    }
    for (const char k_C : key)
    {
        const auto k_U = static_cast<unsigned char>(k_C);
        if (k_U <= 0x20U || k_U >= 0x7FU)
        {
            return false;
        }
    }
    return true;
}

auto StdBundleMetaMac(const Digest& secret, std::string_view body) -> Digest
{
    Hasher h(secret);
    h.Update("agni-std-bundle-meta-mac-2\n");
    h.Update(k_StdBundleMetaHeader);
    h.Update(body);
    return h.GetDigest();
}

auto ParseBundleHex64(std::string_view text) -> std::optional<Digest>
{
    if (text.size() != k_HexSize)
    {
        return std::nullopt;
    }
    Digest out{};
    for (std::size_t i = 0; i < k_HashSize; ++i)
    {
        const auto k_Nibble = [](char c) -> int
        {
            if (c >= '0' && c <= '9')
            {
                return c - '0';
            }
            if (c >= 'a' && c <= 'f')
            {
                return 10 + (c - 'a');
            }
            return -1;
        };
        const int k_Hi = k_Nibble(text[2 * i]);
        const int k_Lo = k_Nibble(text[2 * i + 1]);
        if (k_Hi < 0 || k_Lo < 0)
        {
            return std::nullopt;
        }
        out[i] = static_cast<unsigned char>((static_cast<unsigned int>(k_Hi) << 4U) | static_cast<unsigned int>(k_Lo));
    }
    return out;
}

constexpr std::string_view k_DevDepsMetaHeader = "agni-dev-deps-meta-2\n";
auto DevDepsMetaMac(const Digest& secret, std::string_view body) -> Digest
{
    Hasher h(secret);
    h.Update("agni-dev-deps-meta-mac-2\n");
    h.Update(k_DevDepsMetaHeader);
    h.Update(body);
    return h.GetDigest();
}
} // namespace
auto StdBundleKey(const Digest& secret, std::string_view triple, std::string_view arch,
                  const std::vector<StdBundleMember>& members) -> Digest
{
    Hasher h(secret);
    h.Update("agni-std-bundle-1\n");
    const auto k_PushField = [&](std::string_view field)
    {
        const std::string k_Len = std::to_string(field.size());
        h.Update(k_Len).Update(":").Update(field).Update("\n");
    };
    k_PushField(triple);
    k_PushField(arch);
    const std::string k_Count = std::to_string(members.size());
    h.Update(k_Count).Update("\n");
    for (const auto& m : members)
    {
        h.Update(m.m_CguKey.data(), m.m_CguKey.size());
        h.Update(m.m_ProductDigest.data(), m.m_ProductDigest.size());
    }
    return h.GetDigest();
}

auto FormatStdBundleMeta(const Digest& secret, std::string_view key, const FileDigest& digest) -> std::string
{
    if (!IsValidBundleMetaKey(key))
    {
        return {};
    }
    const std::string k_Body = "key " + std::string(key) + "\nsize " + std::to_string(digest.m_Size) + "\nproduct " +
                               ToHex(digest.m_Digest) + '\n';
    return std::string(k_StdBundleMetaHeader) + "mac " + ToHex(StdBundleMetaMac(secret, k_Body)) + '\n' + k_Body;
}

auto ParseStdBundleMeta(const Digest& secret, std::string_view key, std::string_view bytes) -> std::optional<FileDigest>
{
    if (!IsValidBundleMetaKey(key) || bytes.size() > k_StdBundleMaxMetaBytes ||
        !bytes.starts_with(k_StdBundleMetaHeader))
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_StdBundleMetaHeader.size());
    constexpr std::string_view k_MacTag = "mac ";
    if (bytes.size() < k_MacTag.size() + k_HexSize + 1 || !bytes.starts_with(k_MacTag) ||
        bytes[k_MacTag.size() + k_HexSize] != '\n')
    {
        return std::nullopt;
    }
    const auto k_RecordedMac = ParseBundleHex64(bytes.substr(k_MacTag.size(), k_HexSize));
    if (!k_RecordedMac)
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_MacTag.size() + k_HexSize + 1);
    if (!DigestEqual(*k_RecordedMac, StdBundleMetaMac(secret, bytes)))
    {
        return std::nullopt;
    }
    const auto k_NextLine = [&]() -> std::optional<std::string_view>
    {
        const auto k_Nl = bytes.find('\n');
        if (k_Nl == std::string_view::npos)
        {
            return std::nullopt;
        }
        const std::string_view k_Line = bytes.substr(0, k_Nl);
        bytes.remove_prefix(k_Nl + 1);
        return k_Line;
    };
    const auto k_KeyLine = k_NextLine();
    const auto k_SizeLine = k_NextLine();
    const auto k_ProdLine = k_NextLine();
    if (!k_KeyLine || !k_SizeLine || !k_ProdLine || !bytes.empty())
    {
        return std::nullopt;
    }
    if (!k_KeyLine->starts_with("key ") || k_KeyLine->substr(4) != key || !k_SizeLine->starts_with("size ") ||
        !k_ProdLine->starts_with("product "))
    {
        return std::nullopt;
    }
    const auto k_Size = LinkInternal::ParseBundleU64(k_SizeLine->substr(5), k_StdBundleMaxBytes);
    const auto k_Prod = ParseBundleHex64(k_ProdLine->substr(8));
    if (!k_Size || !k_Prod)
    {
        return std::nullopt;
    }
    return FileDigest{*k_Prod, *k_Size};
}

auto DevDepsKey(const Digest& secret, const DevDepsKeyInput& input) -> Digest
{
    Hasher h(secret);
    h.Update("agni-dev-deps-3\n");
    const auto k_PushField = [&](std::string_view field)
    {
        const std::string k_Len = std::to_string(field.size());
        h.Update(k_Len).Update(":").Update(field).Update("\n");
    };
    k_PushField(input.m_Triple);
    k_PushField(input.m_Arch);
    k_PushField(input.m_DebugName);
    k_PushField(input.m_LinkerIdentity);
    k_PushField(input.m_RuntimeFp);
    k_PushField(input.m_Int128Fp);
    k_PushField(input.m_IncludeRuntime ? "rt=1" : "rt=0");
    if (input.m_OptLevel != 0)
    {
        k_PushField("opt=" + std::to_string(input.m_OptLevel));
    }
    if (input.m_ExportListDigest)
    {
        k_PushField("exports=" + ToHex(*input.m_ExportListDigest));
    }

    std::vector<std::string> sysSorted = input.m_SystemLinks;
    LinkInternal::SortUniqueStrings(sysSorted);
    h.Update("sys:").Update(std::to_string(sysSorted.size())).Update("\n");
    for (const auto& s : sysSorted)
    {
        k_PushField(s);
    }

    std::vector<StdBundleMember> stdSorted = input.m_StdMembers;
    std::sort(stdSorted.begin(), stdSorted.end(),
              [](const StdBundleMember& a, const StdBundleMember& b)
              {
                  if (a.m_CguKey != b.m_CguKey)
                  {
                      return a.m_CguKey < b.m_CguKey;
                  }
                  return a.m_ProductDigest < b.m_ProductDigest;
              });
    h.Update("std:").Update(std::to_string(stdSorted.size())).Update("\n");
    for (const auto& m : stdSorted)
    {
        h.Update(m.m_CguKey.data(), m.m_CguKey.size());
        h.Update(m.m_ProductDigest.data(), m.m_ProductDigest.size());
    }

    std::vector<DevDepsVendorMember> vendorSorted = input.m_VendorMembers;
    std::sort(vendorSorted.begin(), vendorSorted.end(),
              [](const DevDepsVendorMember& a, const DevDepsVendorMember& b)
              {
                  if (a.m_Name != b.m_Name)
                  {
                      return a.m_Name < b.m_Name;
                  }
                  return a.m_RawDigest < b.m_RawDigest;
              });
    h.Update("vendor:").Update(std::to_string(vendorSorted.size())).Update("\n");
    for (const auto& v : vendorSorted)
    {
        k_PushField(v.m_Name);
        k_PushField(v.m_RawDigest);
    }
    return h.GetDigest();
}

auto FormatDevDepsMeta(const Digest& secret, std::string_view key, const DevDepsMeta& meta) -> std::string
{
    if (!IsValidBundleMetaKey(key))
    {
        return {};
    }
    const std::string k_Body = "key " + std::string(key) + "\ndll_size " + std::to_string(meta.m_Dll.m_Size) +
                               "\ndll_product " + ToHex(meta.m_Dll.m_Digest) + "\nlib_size " +
                               std::to_string(meta.m_Implib.m_Size) + "\nlib_product " + ToHex(meta.m_Implib.m_Digest) +
                               '\n';
    return std::string(k_DevDepsMetaHeader) + "mac " + ToHex(DevDepsMetaMac(secret, k_Body)) + '\n' + k_Body;
}

auto ParseDevDepsMeta(const Digest& secret, std::string_view key, std::string_view bytes) -> std::optional<DevDepsMeta>
{
    if (!IsValidBundleMetaKey(key) || bytes.size() > k_DevDepsMaxMetaBytes || !bytes.starts_with(k_DevDepsMetaHeader))
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_DevDepsMetaHeader.size());
    constexpr std::string_view k_MacTag = "mac ";
    if (bytes.size() < k_MacTag.size() + k_HexSize + 1 || !bytes.starts_with(k_MacTag) ||
        bytes[k_MacTag.size() + k_HexSize] != '\n')
    {
        return std::nullopt;
    }
    const auto k_RecordedMac = ParseBundleHex64(bytes.substr(k_MacTag.size(), k_HexSize));
    if (!k_RecordedMac)
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_MacTag.size() + k_HexSize + 1);
    if (!DigestEqual(*k_RecordedMac, DevDepsMetaMac(secret, bytes)))
    {
        return std::nullopt;
    }
    const auto k_NextLine = [&]() -> std::optional<std::string_view>
    {
        const auto k_Nl = bytes.find('\n');
        if (k_Nl == std::string_view::npos)
        {
            return std::nullopt;
        }
        const std::string_view k_Line = bytes.substr(0, k_Nl);
        bytes.remove_prefix(k_Nl + 1);
        return k_Line;
    };
    const auto k_L0 = k_NextLine();
    const auto k_L1 = k_NextLine();
    const auto k_L2 = k_NextLine();
    const auto k_L3 = k_NextLine();
    const auto k_L4 = k_NextLine();
    if (!k_L0 || !k_L1 || !k_L2 || !k_L3 || !k_L4 || !bytes.empty())
    {
        return std::nullopt;
    }
    if (!k_L0->starts_with("key ") || k_L0->substr(4) != key || !k_L1->starts_with("dll_size ") ||
        !k_L2->starts_with("dll_product ") || !k_L3->starts_with("lib_size ") || !k_L4->starts_with("lib_product "))
    {
        return std::nullopt;
    }
    const auto k_DllSize = LinkInternal::ParseBundleU64(k_L1->substr(9), k_DevDepsMaxBytes);
    const auto k_DllProd = ParseBundleHex64(k_L2->substr(12));
    const auto k_LibSize = LinkInternal::ParseBundleU64(k_L3->substr(9), k_DevDepsMaxBytes);
    const auto k_LibProd = ParseBundleHex64(k_L4->substr(12));
    if (!k_DllSize || *k_DllSize == 0 || !k_DllProd || !k_LibSize || !k_LibProd)
    {
        return std::nullopt;
    }
    return DevDepsMeta{FileDigest{*k_DllProd, *k_DllSize}, FileDigest{*k_LibProd, *k_LibSize}};
}

} // namespace Agni
