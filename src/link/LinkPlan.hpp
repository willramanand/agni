#pragma once

#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace Agni
{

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
// Resolved LLVM triple of the host compiler build (never hardcoded to x86_64).
[[nodiscard]]
auto NativeHostTriple() -> std::string_view;

[[nodiscard]]
auto LinkCommand(const std::vector<std::string>& objects, const std::filesystem::path& output,
                 const std::filesystem::path& responseFile, const std::vector<std::string>& extra = {},
                 std::string_view targetTriple = {}, const std::filesystem::path& linkerOverride = {})
    -> std::expected<std::vector<std::string>, std::string>;
// RF2.a1 (history.md#library-output): the captured `clang -### -shared` line,
// expanded like LinkCommand (Windows: `-dll`, no `-implib:`, the caller adds
// `/IMPLIB:`; Linux: `-shared`). Unavailable (not captured on this host) when
// SharedLinkAvailable() is false.
auto SharedLinkAvailable() -> bool;
[[nodiscard]]
auto SharedLinkCommand(const std::vector<std::string>& objects, const std::filesystem::path& output,
                       const std::filesystem::path& responseFile, const std::vector<std::string>& extra = {},
                       std::string_view targetTriple = {}, const std::filesystem::path& linkerOverride = {})
    -> std::expected<std::vector<std::string>, std::string>;
// RF2.a1: a static library of `members` (objects + archives, archive members
// flattened): `lld-link /lib` on Windows, `llvm-ar qcsDL` on Linux;
// deterministic bytes. The output must not exist (llvm-ar appends). Unavailable
// when ArchiveAvailable() is false.
auto ArchiveAvailable() -> bool;
[[nodiscard]]
auto ArchiveCommand(const std::vector<std::string>& members, const std::filesystem::path& output,
                    const std::filesystem::path& responseFile, std::string_view targetTriple = {},
                    const std::filesystem::path& archiverOverride = {})
    -> std::expected<std::vector<std::string>, std::string>;
// Generates a Windows COFF import library directly from a `.def` file via
// `lld-link /LIB /DEF:... /MACHINE:... /OUT:...` so sharded DLLs with mutual
// calls can resolve against each other's import libraries before linking.
[[nodiscard]]
auto ImportLibFromDefCommand(const std::filesystem::path& defPath, std::string_view arch,
                             const std::filesystem::path& output,
                             const std::filesystem::path& archiverOverride = {})
    -> std::expected<std::vector<std::string>, std::string>;

} // namespace Agni
