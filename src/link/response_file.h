#ifndef AGNI_SRC_LINK_RESPONSE_FILE_H_
#define AGNI_SRC_LINK_RESPONSE_FILE_H_

#include <cstddef>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace crux {

// 30000 (headroom under Windows' 32767); test-only
// AGNI_INTERNAL_LINK_RSP_THRESHOLD=N overrides it (0 = always use a response
// file).
std::size_t LinkResponseThreshold();
// One argument as the host linker's response-file tokenizer reads it back:
// lld-link (Windows rules: backslashes literal unless they precede a quote) or
// ld.lld (GNU rules: backslash escapes the next character).
std::string ResponseFileArgument(std::string_view argument);

// The joined line, or linker + `@response_file` when it is over
// LinkResponseThreshold().
[[nodiscard]] std::expected<std::vector<std::string>, std::string>
WithResponseFile(std::vector<std::string> arguments,
                 const std::filesystem::path& response_file);

}  // namespace crux

#endif  // AGNI_SRC_LINK_RESPONSE_FILE_H_
