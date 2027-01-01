#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "protocol/Json.hpp"
#include "query/QueryTypes.hpp"

namespace Agni::Query
{

// Detects `--format json` or `--format=json` before full flag validation.
[[nodiscard]]
auto WantsJsonFormat(int argc, const char* const* argv) -> bool;

// Strips ANSI CSI/OSC/control sequences and C0/C1 control characters except '\n' and '\t'.
[[nodiscard]]
auto SanitizeTerminalText(std::string_view text) -> std::string;

// Formats a single argument for safe copy-paste in the host platform's default shell
// (POSIX single-quoting on Unix; PowerShell single-quoting on Windows).
[[nodiscard]]
auto FormatArgvTokenForShell(std::string_view arg) -> std::string;

// Formats an argv vector as a space-separated shell command line.
[[nodiscard]]
auto FormatArgvForShell(const std::vector<std::string>& argv) -> std::string;

// Appends non-empty selection flags (--language, --target, --manifest-path) to argv.
void AppendSelectionFlags(const std::optional<std::string>& language, const std::optional<std::string>& target,
                          const std::optional<std::string>& manifestPath, std::vector<std::string>& argv);

[[nodiscard]]
auto MakeToolchainInfo(std::string_view buildId) -> ToolchainInfo;

[[nodiscard]]
auto BuildEnvelope(std::string_view command, QueryStatus status, const ToolchainInfo& toolchain,
                   const SelectionInfo& selection, Protocol::Json data, const std::vector<QueryWarning>& warnings,
                   const std::optional<QueryError>& error) -> Protocol::Json;

void WriteJsonLine(const Protocol::Json& json);

auto EmitError(std::string_view command, OutputFormat format, const ToolchainInfo& toolchain,
               const SelectionInfo& selection, const QueryError& error, int exitCode) -> int;

} // namespace Agni::Query
