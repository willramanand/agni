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
