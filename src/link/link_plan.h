#ifndef AGNI_SRC_LINK_LINK_PLAN_H_
#define AGNI_SRC_LINK_LINK_PLAN_H_

#include <expected>
#include <filesystem>
#include <string>
#include <vector>

namespace Agni {

// The configured native link (config.hpp, scripts/link_command.cmake): the
// captured driver arguments with the placeholder input replaced by `objects`
// and the placeholder output (alone or as a flag's suffix, e.g. `-out:`) by
// `output`.
//
// A line longer than `LinkResponseThreshold()` characters once joined
// (fast-builds P1c 12a: Windows refuses command lines over 32767, reached by
// ~300 objects under a deep cache path) is written to `response_file` instead,
// one quoted argument per line, and the command becomes linker +
// `@response_file`. The caller owns `response_file`'s directory: Agni passes
// its private, link-checked staging directory, written under the output lock.
// `extra` is appended after the captured arguments (H1.1: the debug link
// options).
[[nodiscard]] std::expected<std::vector<std::string>, std::string> LinkCommand(
    const std::vector<std::string>& objects,
    const std::filesystem::path& output,
    const std::filesystem::path& response_file,
    const std::vector<std::string>& extra = {});
// RF2.a1 (history.md#library-output): the captured `clang -### -shared` line,
// expanded like LinkCommand (Windows: `-dll`, no `-implib:`, the caller adds
// `/IMPLIB:`; Linux: `-shared`). Unavailable (not captured on this host) when
// SharedLinkAvailable() is false.
bool SharedLinkAvailable();
[[nodiscard]] std::expected<std::vector<std::string>, std::string>
SharedLinkCommand(const std::vector<std::string>& objects,
                  const std::filesystem::path& output,
                  const std::filesystem::path& response_file,
                  const std::vector<std::string>& extra = {});
// RF2.a1: a static library of `members` (objects + archives, archive members
// flattened): `lld-link /lib` on Windows, `llvm-ar qcsDL` on Linux;
// deterministic bytes. The output must not exist (llvm-ar appends). Unavailable
// when ArchiveAvailable() is false.
bool ArchiveAvailable();
[[nodiscard]] std::expected<std::vector<std::string>, std::string>
ArchiveCommand(const std::vector<std::string>& members,
               const std::filesystem::path& output,
               const std::filesystem::path& response_file);

}  // namespace Agni

#endif  // AGNI_SRC_LINK_LINK_PLAN_H_
