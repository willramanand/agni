// Text positions, paths and URIs.
#include "lsp/Positions.hpp"
#include "lsp/Documents.hpp"

#include <algorithm>
#include <array>
#include <climits>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace Agni::Lsp
{
namespace
{
auto HexValue(char c) -> int
{
    if (c >= '0' && c <= '9')
    {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f')
    {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F')
    {
        return c - 'A' + 10;
    }
    return -1;
}
} // namespace
auto SequenceLength(unsigned char lead) -> size_t
{
    if (lead < 0x80)
    {
        return 1;
    }
    if (lead >= 0xf0)
    {
        return 4;
    }
    if (lead >= 0xe0)
    {
        return 3;
    }
    return lead >= 0xc0 ? 2 : 1;
}
auto LowerAscii(std::string text) -> std::string
{
    for (auto& c : text)
    {
        if (c >= 'A' && c <= 'Z')
        {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return text;
}
auto FromU8(const std::u8string& text) -> std::string
{
    return {text.begin(), text.end()};
}
auto TryPathString(const Fs::path& path) -> std::expected<std::string, std::string>
{
#ifdef _WIN32
    const std::wstring& wide = path.native();
    if (wide.empty())
    {
        return std::string();
    }
    if (wide.size() > static_cast<size_t>(INT_MAX))
    {
        return std::unexpected(std::string("path length exceeds Windows conversion limit"));
    }
    for (size_t i = 0; i < wide.size(); ++i)
    {
        const wchar_t k_C = wide[i];
        if (k_C >= 0xd800 && k_C <= 0xdbff)
        {
            if (i + 1 >= wide.size() || wide[i + 1] < 0xdc00 || wide[i + 1] > 0xdfff)
            {
                return std::unexpected(std::string("No mapping for the Unicode character exists in the target "
                                                   "multi-byte code page."));
            }
            ++i;
        }
        else if (k_C >= 0xdc00 && k_C <= 0xdfff)
        {
            return std::unexpected(std::string("No mapping for the Unicode character exists in the target "
                                               "multi-byte code page."));
        }
    }
    const UINT k_Codepage = AreFileApisANSI() ? GetACP() : GetOEMCP();
    // UTF-8 (65001) and GB18030 (54936) disallow WC_NO_BEST_FIT_CHARS and
    // lpUsedDefaultChar in WideCharToMultiByte.
    const bool k_NoDefaultChar = k_Codepage == CP_UTF8 || k_Codepage == 54936;
    const DWORD k_Flags = k_NoDefaultChar ? WC_ERR_INVALID_CHARS : WC_NO_BEST_FIT_CHARS;
    BOOL unmapped = FALSE;
    BOOL* usedDefault = k_NoDefaultChar ? nullptr : &unmapped;
    const int k_Size = WideCharToMultiByte(k_Codepage, k_Flags, wide.data(), static_cast<int>(wide.size()), nullptr, 0,
                                           nullptr, usedDefault);
    if (k_Size <= 0 || unmapped)
    {
        return std::unexpected(std::string("No mapping for the Unicode character exists in the target "
                                           "multi-byte code page."));
    }
    std::string out(static_cast<size_t>(k_Size), '\0');
    const int k_Written = WideCharToMultiByte(k_Codepage, k_Flags, wide.data(), static_cast<int>(wide.size()),
                                              out.data(), k_Size, nullptr, usedDefault);
    if (k_Written <= 0 || unmapped)
    {
        return std::unexpected(std::string("No mapping for the Unicode character exists in the target "
                                           "multi-byte code page."));
    }
    return out;
#else
    return path.string();
#endif
}
// Display name for syntax-only work (symbols, formatting); never used to locate
// files.
auto DisplayPath(const Fs::path& path) -> std::string
{
    auto converted = TryPathString(path);
    return converted ? std::move(*converted) : FromU8(path.generic_u8string());
}
auto PathKey(const Fs::path& path) -> std::string
{
    std::error_code error;
    auto normal = Fs::weakly_canonical(path, error);
    if (error)
    {
        normal = Fs::absolute(path, error).lexically_normal();
    }
    auto key = FromU8(normal.generic_u8string());
#ifdef _WIN32
    key = LowerAscii(std::move(key));
#endif
    return key;
}
auto Overlays::Text(const Fs::path& path) const -> const std::string*
{
    if (m_Texts.empty())
    {
        return nullptr;
    }
    // Import discovery tries thousands of nonexistent candidates. The final
    // component of a missing path survives weak canonicalization, even when a
    // parent is a link. Existing files (including aliases) use the full key.
    std::error_code error;
    if (!Fs::exists(path, error) && !error)
    {
#ifdef _WIN32
        const auto k_Name = LowerAscii(FromU8(path.filename().generic_u8string()));
#else
        const auto k_Name = FromU8(path.filename().generic_u8string());
#endif
        if (!k_Name.empty() && k_Name != "." && k_Name != "..")
        {
            const auto k_Suffix = '/' + k_Name;
            if (std::none_of(m_Texts.begin(), m_Texts.end(),
                             [&](const auto& item)
                             {
                                 return item.first.ends_with(k_Suffix);
                             }))
            {
                return nullptr;
            }
        }
    }
    return TextByKey(PathKey(path));
}
auto UriPath(const std::string& uri) -> std::optional<Fs::path>
{
    if (LowerAscii(uri.substr(0, 7)) != "file://")
    {
        return {};
    }
    std::string decoded;
    for (size_t i = 7; i < uri.size(); ++i)
    {
        if (uri[i] == '%' && i + 2 < uri.size() && HexValue(uri[i + 1]) >= 0 && HexValue(uri[i + 2]) >= 0)
        {
            decoded += static_cast<char>(HexValue(uri[i + 1]) * 16 + HexValue(uri[i + 2]));
            i += 2;
        }
        else if (uri[i] == '?' || uri[i] == '#')
        {
            break;
        }
        else
        {
            decoded += uri[i];
        }
    }
    if (decoded.empty() || decoded.find('\0') != std::string::npos)
    {
        return {};
    }
    if (decoded[0] != '/')
    {
        decoded = "//" + decoded; // file://server/share UNC authority
    }
#ifdef _WIN32
    if (decoded.size() >= 3 && decoded[0] == '/' && decoded[2] == ':')
    {
        decoded.erase(0, 1);
    }
#endif
    return Fs::path(std::u8string(decoded.begin(), decoded.end())).lexically_normal();
}
auto PathUri(const Fs::path& path) -> std::string
{
    static constexpr std::array<char, 16> k_Hex = {'0', '1', '2', '3', '4', '5', '6', '7',
                                                   '8', '9', 'A', 'B', 'C', 'D', 'E', 'F'};
    const auto k_Generic = FromU8(path.generic_u8string());
    std::string encoded;
    for (const char k_Raw : k_Generic)
    {
        const auto k_C = static_cast<unsigned char>(k_Raw);
        if ((k_C >= 'a' && k_C <= 'z') || (k_C >= 'A' && k_C <= 'Z') || (k_C >= '0' && k_C <= '9') || k_C == '-' ||
            k_C == '.' || k_C == '_' || k_C == '~' || k_C == '/' || k_C == ':')
        {
            encoded += k_Raw;
        }
        else
        {
            encoded += '%';
            encoded += k_Hex[k_C >> 4U];
            encoded += k_Hex[k_C & 0xfU];
        }
    }
    if (encoded.starts_with("//"))
    {
        return "file:" + encoded;
    }
    return encoded.starts_with('/') ? "file://" + encoded : "file:///" + encoded;
}
} // namespace Agni::Lsp
