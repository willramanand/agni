#pragma once

#include <expected>
#include <filesystem>
#include <string>
#include <utility>

#include "source/SourceFile.hpp"

namespace Agni
{
struct FormatOptions
{
    size_t m_IndentWidth = 4;
    size_t m_LineWidth = 100;
    bool m_UseTabs = false;
    enum Braces
    {
        Attached,
        NextLine
    } m_Braces = Attached;
    enum Wrapping
    {
        Width,
        Preserve,
        Always
    } m_Wrapping = Width;
    enum Commas
    {
        Keep,
        Multiline
    } m_Commas = Keep;
    // Auto = the first line end outside comments in the input (LF when there is
    // none), D206.
    enum Newline
    {
        Auto,
        Lf,
        Crlf
    } m_Newline = Auto;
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
