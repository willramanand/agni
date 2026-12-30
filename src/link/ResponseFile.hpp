#pragma once

#include <cstddef>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace Agni
{

// Which response-file escaping syntax the invoked tool expects.
// Clang driver, ld.lld (GNU ELF flavor), and llvm-ar always use GNU rules
// even on Windows hosts; lld-link uses Windows CommandLineToArgvW rules.
enum class ResponseFileFlavor
{
    Host,
    Gnu,
    Windows
};

// 30000 (headroom under Windows' 32767); test-only
// AGNI_INTERNAL_LINK_RSP_THRESHOLD=N overrides it (0 = always use a response
// file).
auto LinkResponseThreshold() -> std::size_t;
// One argument as the target linker/driver response-file tokenizer reads it back:
// Windows rules (backslashes literal unless they precede a quote) or
// GNU rules (backslash escapes the next character).
auto ResponseFileArgument(std::string_view argument) -> std::string;
auto ResponseFileArgument(std::string_view argument, ResponseFileFlavor flavor) -> std::string;

// The joined line, or linker + `@response_file` when it is over
// LinkResponseThreshold().
[[nodiscard]]
auto WithResponseFile(std::vector<std::string> arguments, const std::filesystem::path& responseFile,
                      ResponseFileFlavor flavor = ResponseFileFlavor::Host)
    -> std::expected<std::vector<std::string>, std::string>;

} // namespace Agni
