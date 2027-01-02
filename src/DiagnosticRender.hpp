#pragma once

#include "diagnostics/Diagnostic.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "source/SourceFile.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni
{

auto ValidColorValue(std::string_view value) -> bool;
auto ValidDiagnosticStyle(std::string_view value) -> bool;

auto StdoutTerminal() -> bool;
auto EnableTerminalVt(bool forStdout) -> bool;

auto ResolveColor(std::string_view flag, bool json, bool forStdout = false) -> bool;
enum class DiagnosticStyle
{
    Short,
    Plain,
    Rich
};
auto ResolveDiagnosticStyle(std::string_view styleFlag, std::string_view colorFlag, bool json) -> DiagnosticStyle;
auto DiagnosticStyleName(DiagnosticStyle style) -> const char*;

void SetDiagnosticColor(bool enabled);
auto DiagnosticColor() -> bool;
void SetDiagnosticStyle(DiagnosticStyle style);
auto CurrentDiagnosticStyle() -> DiagnosticStyle;

struct AnsiPalette
{
    std::string_view m_Reset;
    std::string_view m_Bold;
    std::string_view m_RedBold;
    std::string_view m_YellowBold;
    std::string_view m_BlueBold;
    std::string_view m_CyanBold;
    std::string_view m_GreenBold;
};

auto MakeAnsiPalette(bool color) -> AnsiPalette;

void RenderDiagnosticsHuman(const Source& primarySource,
                            const std::vector<std::pair<const Diagnostic*, const char*>>& all, std::ostream& err,
                            bool color, enum DiagnosticStyle style, bool denyWarnings);

auto Sha256Hex(std::string_view data) -> std::string;

auto Sha256FileHex(const std::filesystem::path& path, uint64_t& outSize,
                   uint64_t maxBytes = uint64_t{2} * 1024 * 1024 * 1024) -> std::optional<std::string>;

} // namespace Agni
