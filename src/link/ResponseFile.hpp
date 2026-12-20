#pragma once

#include <cstddef>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace Agni
{

// 30000 (headroom under Windows' 32767); test-only
// AGNI_INTERNAL_LINK_RSP_THRESHOLD=N overrides it (0 = always use a response
// file).
auto LinkResponseThreshold() -> std::size_t;
// One argument as the host linker's response-file tokenizer reads it back:
// lld-link (Windows rules: backslashes literal unless they precede a quote) or
// ld.lld (GNU rules: backslash escapes the next character).
auto ResponseFileArgument(std::string_view argument) -> std::string;

// The joined line, or linker + `@response_file` when it is over
// LinkResponseThreshold().
[[nodiscard]]
auto WithResponseFile(std::vector<std::string> arguments, const std::filesystem::path& responseFile)
    -> std::expected<std::vector<std::string>, std::string>;

} // namespace Agni
