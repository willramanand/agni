#pragma once

#include <expected>
#include <filesystem>
#include <string>
#include <utility>

#include "model/LanguageMode.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
struct FormatOptions
{
    size_t m_IndentWidth = 4;
    size_t m_LineWidth = 100;
    bool m_UseTabs = false;
    enum class Braces
    {
        Attached,
        NextLine
    };
    enum class Wrapping
    {
        Width,
        Preserve,
        Always
    };
    enum class Commas
    {
        Keep,
        Multiline
    };
    // Auto = the first line end outside comments in the input (LF when there is
    // none), D206.
    enum class Newline
    {
        Auto,
        Lf,
        Crlf
    };
    Braces m_Braces = Braces::Attached;
    Wrapping m_Wrapping = Wrapping::Width;
    Commas m_Commas = Commas::Keep;
    Newline m_Newline = Newline::Auto;
    bool m_SortImports = false;
    LanguageMode m_LanguageMode = k_DefaultLanguageMode;
};
struct FormatConfiguration
{
    FormatOptions m_Options;
    std::filesystem::path m_Path;
};
struct FormatError
{
    std::string m_Code;
    std::string m_Message;
    FormatError(std::string code, std::string message) : m_Code(std::move(code)), m_Message(std::move(message))
    {
    }
    [[nodiscard]]
    auto What() const noexcept -> const char*
    {
        return m_Message.c_str();
    }
};
auto DisplayFormatPath(const std::filesystem::path& path) -> std::expected<std::string, FormatError>;
auto ReadFormatConfiguration(const std::filesystem::path& logicalFile, const std::filesystem::path& explicitConfig = {})
    -> std::expected<FormatConfiguration, FormatError>;
// Parses syntax only. On failure Source retains diagnostics (with code
// FMT0003) or FormatError carries FMT0001/FMT0002.
auto FormatSource(Source& source, const FormatOptions& options = {}) -> std::expected<std::string, FormatError>;
auto RunFormatter(int argc, char** argv) -> int;
} // namespace Agni
