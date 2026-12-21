#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <system_error>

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
#include "platform/Files.hpp"
#include "TomlInclude.hpp"

namespace Agni
{
namespace Fs = std::filesystem;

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
    const UINT k_Codepage = AreFileApisANSI() ? GetACP() : GetOEMCP();
    const bool k_IsUtf8 = k_Codepage == CP_UTF8;
    const DWORD k_Flags = k_IsUtf8 ? WC_ERR_INVALID_CHARS : WC_NO_BEST_FIT_CHARS;
    BOOL unmapped = FALSE;
    BOOL* usedDefault = k_IsUtf8 ? nullptr : &unmapped;
    const int k_Size = WideCharToMultiByte(k_Codepage, k_Flags, wide.data(), static_cast<int>(wide.size()), nullptr, 0,
                                           nullptr, usedDefault);
    if (k_Size <= 0 || unmapped)
    {
        return std::unexpected(FormatError("FMT0002",
                                           "No mapping for the Unicode character exists in the target multi-byte "
                                           "code page."));
    }
    std::string out(static_cast<size_t>(k_Size), '\0');
    const int k_Written = WideCharToMultiByte(k_Codepage, k_Flags, wide.data(), static_cast<int>(wide.size()),
                                              out.data(), k_Size, nullptr, usedDefault);
    if (k_Written <= 0 || unmapped)
    {
        return std::unexpected(FormatError("FMT0002",
                                           "No mapping for the Unicode character exists in the target multi-byte "
                                           "code page."));
    }
    return out;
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
            const auto k_PathText = DisplayFormatPath(result.m_Path);
            if (!k_PathText)
            {
                return std::unexpected(k_PathText.error());
            }
            return std::unexpected(FormatError("FMT0001", "missing formatter configuration: " + *k_PathText));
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
                    const auto k_PathText = DisplayFormatPath(k_Candidate);
                    if (!k_PathText)
                    {
                        return std::unexpected(k_PathText.error());
                    }
                    return std::unexpected(
                        FormatError("FMT0001", "formatter configuration is not a file: " + *k_PathText));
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
    if (result.m_Path.empty())
    {
        return result;
    }
    const auto k_PathText = DisplayFormatPath(result.m_Path);
    if (!k_PathText)
    {
        return std::unexpected(k_PathText.error());
    }
    // Bounded by the bytes read, not the stat size (a /proc-style file reports
    // 0).
    const auto k_Input = ReadBounded(result.m_Path, 65536);
    if (k_Input.m_Status == BoundedRead::Status::TooLarge)
    {
        return std::unexpected(FormatError("FMT0001", "formatter configuration exceeds 64 KiB: " + *k_PathText));
    }
    if (k_Input.m_Status != BoundedRead::Status::Ok)
    {
        return std::unexpected(FormatError("FMT0001", "cannot read formatter configuration: " + *k_PathText));
    }
    auto parsed = TryParseToml(k_Input.m_Text, *k_PathText);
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
            return std::unexpected(FormatError("FMT0001", "invalid formatter setting 'profile' in " + *k_PathText));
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
                FormatError("FMT0001", "invalid formatter setting '" + k_Name + "' in " + *k_PathText));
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
                FormatError("FMT0001", "unknown formatter setting '" + k_Name + "' in " + *k_PathText));
        }
    }
    return result;
}
} // namespace Agni
