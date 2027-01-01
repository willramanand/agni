#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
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

#include "format/Formatter.hpp"
#include "model/LanguageMode.hpp"
#include "platform/Files.hpp"
#include "platform/InputLimits.hpp"
#include "TomlInclude.hpp"

namespace Agni
{
namespace Fs = std::filesystem;

namespace
{
#ifdef _WIN32
void AppendUtf8(std::string& out, uint32_t scalar)
{
    if (scalar <= 0x7fU)
    {
        out.push_back(static_cast<char>(scalar));
    }
    else if (scalar <= 0x7ffU)
    {
        out.push_back(static_cast<char>(0xc0U | (scalar >> 6U)));
        out.push_back(static_cast<char>(0x80U | (scalar & 0x3fU)));
    }
    else if (scalar <= 0xffffU)
    {
        out.push_back(static_cast<char>(0xe0U | (scalar >> 12U)));
        out.push_back(static_cast<char>(0x80U | ((scalar >> 6U) & 0x3fU)));
        out.push_back(static_cast<char>(0x80U | (scalar & 0x3fU)));
    }
    else
    {
        out.push_back(static_cast<char>(0xf0U | (scalar >> 18U)));
        out.push_back(static_cast<char>(0x80U | ((scalar >> 12U) & 0x3fU)));
        out.push_back(static_cast<char>(0x80U | ((scalar >> 6U) & 0x3fU)));
        out.push_back(static_cast<char>(0x80U | (scalar & 0x3fU)));
    }
}
#endif

auto LosslessPathText(const Fs::path& path) -> std::string
{
    if (const auto k_Text = DisplayFormatPath(path))
    {
        return *k_Text;
    }
#ifdef _WIN32
    static constexpr std::string_view k_Hex = "0123456789abcdef";
    const auto k_AppendEscape = [](std::string& out, uint16_t unit)
    {
        const unsigned k_U = unit;
        out += "\\u";
        out.push_back(k_Hex[(k_U >> 12U) & 0xfU]);
        out.push_back(k_Hex[(k_U >> 8U) & 0xfU]);
        out.push_back(k_Hex[(k_U >> 4U) & 0xfU]);
        out.push_back(k_Hex[k_U & 0xfU]);
    };
    const std::wstring& wide = path.native();
    std::string out;
    out.reserve(wide.size());
    for (size_t i = 0; i < wide.size(); ++i)
    {
        const auto k_Unit = static_cast<uint16_t>(wide[i]);
        if (k_Unit >= 0xd800U && k_Unit <= 0xdbffU)
        {
            if (i + 1 < wide.size())
            {
                const auto k_Low = static_cast<uint16_t>(wide[i + 1]);
                if (k_Low >= 0xdc00U && k_Low <= 0xdfffU)
                {
                    const uint32_t k_Scalar =
                        0x10000U + ((static_cast<uint32_t>(k_Unit - 0xd800U) << 10U) | (k_Low - 0xdc00U));
                    AppendUtf8(out, k_Scalar);
                    ++i;
                    continue;
                }
            }
            k_AppendEscape(out, k_Unit);
        }
        else if (k_Unit >= 0xdc00U && k_Unit <= 0xdfffU)
        {
            k_AppendEscape(out, k_Unit);
        }
        else
        {
            AppendUtf8(out, k_Unit);
        }
    }
    return out;
#else
    return path.string();
#endif
}

auto DetectManifestLanguageMode(const Fs::path& path) -> std::expected<LanguageMode, FormatError>
{
    if (path.empty())
    {
        return k_DefaultLanguageMode;
    }
    std::error_code ec;
    const auto k_Abs = Fs::absolute(path, ec);
    if (ec)
    {
        return std::unexpected(FormatError("FMT0002", ec.message()));
    }
    auto directory = k_Abs.lexically_normal();
    const bool k_IsDir = Fs::is_directory(directory, ec);
    if (ec && ec != std::errc::no_such_file_or_directory && ec != std::errc::not_a_directory)
    {
        return std::unexpected(FormatError("FMT0002", ec.message()));
    }
    if (!k_IsDir)
    {
        directory = directory.parent_path();
    }
    for (;;)
    {
        const auto k_Manifest = directory / "agni.toml";
        std::error_code manifestEc;
        if (Fs::is_regular_file(k_Manifest, manifestEc) && !manifestEc)
        {
            const auto k_Input = ReadBounded(k_Manifest, MetadataSizeLimit());
            if (k_Input.m_Status != BoundedRead::Status::Ok)
            {
                return k_DefaultLanguageMode;
            }
            const std::string k_Label = LosslessPathText(k_Manifest);
            auto parsed = TryParseToml(k_Input.m_Text, k_Label);
            if (!parsed)
            {
                return k_DefaultLanguageMode;
            }
            if (const auto* pkg = (*parsed)["package"].as_table(); pkg && pkg->contains("language"))
            {
                const auto* lang = (*pkg)["language"].as_string();
                const auto k_Mode = lang ? ParseLanguageMode(lang->get()) : std::nullopt;
                if (!k_Mode)
                {
                    return std::unexpected(
                        FormatError("FMT0001", "[package] language must be \"legacy\" or \"2026\" in " + k_Label));
                }
                return *k_Mode;
            }
            return k_DefaultLanguageMode;
        }
        const auto k_Parent = directory.parent_path();
        if (k_Parent == directory)
        {
            break;
        }
        directory = k_Parent;
    }
    return k_DefaultLanguageMode;
}
} // namespace

auto DisplayFormatPath(const Fs::path& path) -> std::expected<std::string, FormatError>
{
#ifdef _WIN32
    const std::wstring& wide = path.native();
    if (wide.empty())
    {
        return std::string();
    }
    for (size_t i = 0; i < wide.size(); ++i)
    {
        const wchar_t k_C = wide[i];
        if (k_C >= 0xd800 && k_C <= 0xdbff)
        {
            if (i + 1 >= wide.size() || wide[i + 1] < 0xdc00 || wide[i + 1] > 0xdfff)
            {
                return std::unexpected(FormatError("FMT0002",
                                                   "No mapping for the Unicode character exists in the target "
                                                   "multi-byte code page."));
            }
            ++i;
        }
        else if (k_C >= 0xdc00 && k_C <= 0xdfff)
        {
            return std::unexpected(FormatError("FMT0002", "No mapping for the Unicode character exists in the target "
                                                          "multi-byte code page."));
        }
    }
    const auto k_Convert = [&](UINT codepage, DWORD flags, bool checkUnmapped) -> std::optional<std::string>
    {
        BOOL unmapped = FALSE;
        BOOL* usedDefault = checkUnmapped ? &unmapped : nullptr;
        const int k_Size = WideCharToMultiByte(codepage, flags, wide.data(), static_cast<int>(wide.size()), nullptr, 0,
                                               nullptr, usedDefault);
        if (k_Size <= 0 || unmapped)
        {
            return std::nullopt;
        }
        std::string out(static_cast<size_t>(k_Size), '\0');
        const int k_Written = WideCharToMultiByte(codepage, flags, wide.data(), static_cast<int>(wide.size()),
                                                  out.data(), k_Size, nullptr, usedDefault);
        if (k_Written <= 0 || unmapped)
        {
            return std::nullopt;
        }
        return out;
    };
    const UINT k_Codepage = AreFileApisANSI() ? GetACP() : GetOEMCP();
    const bool k_IsUtf8 = k_Codepage == CP_UTF8;
    if (auto converted = k_Convert(k_Codepage, k_IsUtf8 ? WC_ERR_INVALID_CHARS : WC_NO_BEST_FIT_CHARS, !k_IsUtf8))
    {
        return std::move(*converted);
    }
    // Valid Unicode outside the active ANSI/OEM code page: fall back losslessly to UTF-8.
    if (!k_IsUtf8)
    {
        if (auto utf8 = k_Convert(CP_UTF8, WC_ERR_INVALID_CHARS, false))
        {
            return std::move(*utf8);
        }
    }
    return std::unexpected(FormatError("FMT0002",
                                       "No mapping for the Unicode character exists in the target multi-byte "
                                       "code page."));
#else
    return path.string();
#endif
}

auto ReadFormatConfiguration(const Fs::path& logicalFile, const Fs::path& explicitConfig)
    -> std::expected<FormatConfiguration, FormatError>
{
    FormatConfiguration result;
    std::error_code ec;
    if (!explicitConfig.empty())
    {
        const auto k_Abs = Fs::absolute(explicitConfig, ec);
        if (ec)
        {
            return std::unexpected(FormatError("FMT0002", ec.message()));
        }
        result.m_Path = k_Abs.lexically_normal();
        const bool k_IsFile = Fs::is_regular_file(result.m_Path, ec);
        if (ec && ec != std::errc::no_such_file_or_directory && ec != std::errc::not_a_directory)
        {
            return std::unexpected(FormatError("FMT0002", ec.message()));
        }
        if (!k_IsFile)
        {
            return std::unexpected(
                FormatError("FMT0001", "missing formatter configuration: " + LosslessPathText(result.m_Path)));
        }
    }
    else
    {
        const auto k_Abs = Fs::absolute(logicalFile, ec);
        if (ec)
        {
            return std::unexpected(FormatError("FMT0002", ec.message()));
        }
        auto directory = k_Abs.lexically_normal().parent_path();
        for (;;)
        {
            const auto k_Candidate = directory / "agni-fmt.toml";
            const bool k_Exists = Fs::exists(k_Candidate, ec);
            if (ec)
            {
                return std::unexpected(FormatError("FMT0002", ec.message()));
            }
            if (k_Exists)
            {
                const bool k_IsFile = Fs::is_regular_file(k_Candidate, ec);
                if (ec && ec != std::errc::no_such_file_or_directory && ec != std::errc::not_a_directory)
                {
                    return std::unexpected(FormatError("FMT0002", ec.message()));
                }
                if (!k_IsFile)
                {
                    return std::unexpected(FormatError("FMT0001", "formatter configuration is not a file: " +
                                                                      LosslessPathText(k_Candidate)));
                }
                result.m_Path = k_Candidate;
                break;
            }
            const auto k_Parent = directory.parent_path();
            if (k_Parent == directory)
            {
                break;
            }
            directory = k_Parent;
        }
    }
    auto languageMode = DetectManifestLanguageMode(logicalFile);
    if (!languageMode)
    {
        return std::unexpected(languageMode.error());
    }
    result.m_Options.m_LanguageMode = *languageMode;
    if (result.m_Path.empty())
    {
        return result;
    }
    const auto k_PathLabel = [&]() -> std::string
    {
        return LosslessPathText(result.m_Path);
    };
    // Bounded by the bytes read, not the stat size (a /proc-style file reports
    // 0).
    const auto k_Input = ReadBounded(result.m_Path, 65536);
    if (k_Input.m_Status == BoundedRead::Status::TooLarge)
    {
        return std::unexpected(FormatError("FMT0001", "formatter configuration exceeds 64 KiB: " + k_PathLabel()));
    }
    if (k_Input.m_Status != BoundedRead::Status::Ok)
    {
        return std::unexpected(FormatError("FMT0001", "cannot read formatter configuration: " + k_PathLabel()));
    }
    auto parsed = TryParseToml(k_Input.m_Text, k_PathLabel());
    if (!parsed)
    {
        return std::unexpected(FormatError("FMT0001", "invalid formatter TOML: " + parsed.error().m_Description));
    }
    const toml::table& table = *parsed;
    if (const toml::node* profile = table.get("profile"))
    {
        const auto k_Text = profile->value<std::string>();
        if (!k_Text || (*k_Text != "standard" && *k_Text != "first-party"))
        {
            return std::unexpected(FormatError("FMT0001", "invalid formatter setting 'profile' in " + k_PathLabel()));
        }
        if (*k_Text == "first-party")
        {
            result.m_Options.m_IndentWidth = 4;
            result.m_Options.m_LineWidth = 100;
            result.m_Options.m_UseTabs = false;
            result.m_Options.m_Braces = FormatOptions::Braces::Attached;
            result.m_Options.m_Wrapping = FormatOptions::Wrapping::Width;
            result.m_Options.m_Commas = FormatOptions::Commas::Keep;
            result.m_Options.m_Newline = FormatOptions::Newline::Lf;
            result.m_Options.m_SortImports = true;
        }
    }
    for (const auto& [key, value] : table)
    {
        const std::string k_Name{key.str()};
        if (k_Name == "profile")
        {
            continue;
        }
        const auto k_Invalid = [&]()
        {
            return std::unexpected(
                FormatError("FMT0001", "invalid formatter setting '" + k_Name + "' in " + k_PathLabel()));
        };
        if (k_Name == "indent_width" || k_Name == "line_width")
        {
            const auto k_Number = value.value<int64_t>();
            const int64_t k_Minimum = k_Name == "indent_width" ? 1 : 40;
            const int64_t k_Maximum = k_Name == "indent_width" ? 16 : 240;
            if (!value.is_integer() || !k_Number || *k_Number < k_Minimum || *k_Number > k_Maximum)
            {
                return k_Invalid();
            }
            (k_Name == "indent_width" ? result.m_Options.m_IndentWidth : result.m_Options.m_LineWidth) =
                static_cast<size_t>(*k_Number);
        }
        else if (k_Name == "use_tabs")
        {
            const auto k_Boolean = value.value<bool>();
            if (!value.is_boolean() || !k_Boolean)
            {
                return k_Invalid();
            }
            result.m_Options.m_UseTabs = *k_Boolean;
        }
        else if (k_Name == "sort_imports")
        {
            const auto k_Boolean = value.value<bool>();
            if (!value.is_boolean() || !k_Boolean)
            {
                return k_Invalid();
            }
            result.m_Options.m_SortImports = *k_Boolean;
        }
        else if (k_Name == "brace_style")
        {
            const auto k_Text = value.value<std::string>();
            if (!k_Text || (*k_Text != "attached" && *k_Text != "next_line"))
            {
                return k_Invalid();
            }
            result.m_Options.m_Braces =
                *k_Text == "attached" ? FormatOptions::Braces::Attached : FormatOptions::Braces::NextLine;
        }
        else if (k_Name == "wrap")
        {
            const auto k_Text = value.value<std::string>();
            if (!k_Text || (*k_Text != "width" && *k_Text != "preserve" && *k_Text != "always"))
            {
                return k_Invalid();
            }
            result.m_Options.m_Wrapping = *k_Text == "width"      ? FormatOptions::Wrapping::Width
                                          : *k_Text == "preserve" ? FormatOptions::Wrapping::Preserve
                                                                  : FormatOptions::Wrapping::Always;
        }
        else if (k_Name == "trailing_commas")
        {
            const auto k_Text = value.value<std::string>();
            if (!k_Text || (*k_Text != "preserve" && *k_Text != "multiline"))
            {
                return k_Invalid();
            }
            result.m_Options.m_Commas =
                *k_Text == "preserve" ? FormatOptions::Commas::Keep : FormatOptions::Commas::Multiline;
        }
        else if (k_Name == "newline")
        {
            const auto k_Text = value.value<std::string>();
            if (!k_Text || (*k_Text != "auto" && *k_Text != "lf" && *k_Text != "crlf"))
            {
                return k_Invalid();
            }
            result.m_Options.m_Newline = *k_Text == "auto" ? FormatOptions::Newline::Auto
                                         : *k_Text == "lf" ? FormatOptions::Newline::Lf
                                                           : FormatOptions::Newline::Crlf;
        }
        else
        {
            return std::unexpected(
                FormatError("FMT0001", "unknown formatter setting '" + k_Name + "' in " + k_PathLabel()));
        }
    }
    return result;
}
} // namespace Agni
