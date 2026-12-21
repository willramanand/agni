#pragma once

#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace Agni
{
struct Program;
struct Partition;

// L5.1b: strictly valid `@link::library` library identifier:
// ASCII alphanumeric, `_`, `-`, or `.` only; non-empty; max length
// `max_link_library_name` (128); never starts with `-` or `.`, never ends with
// `.`, never contains `..` (no flags/path traversal).
auto ValidDeclaredLinkLibrary(std::string_view name) -> bool;

// L5.1b: validate all `@link::library` annotations across `program.units` (must
// attach to an `extern C fn` or `extern C let / var`, names valid, distinct
// count per module and per program bounded by `max_link_libraries`). Records
// `E0801` on the offending unit (and propagates to unit 0) and returns false.
auto ValidateDeclaredLinkLibraries(const Program& program) -> bool;

struct ProgramLinkDemands
{
    std::vector<std::string> m_VendorNeeded;
    std::vector<std::string> m_SystemLinks;
};

// L5.1b: derive vendor archives and system libraries from reached `extern C`
// declarations in `cgus` (plus test-only `AGNI_INTERNAL_VENDOR_LINKS` fixture
// overrides on loaded units). Resolve the optional vendor root lazily, only for
// unmarked library names.
[[nodiscard]]
auto TryCollectProgramLinkDemands(const Program& program, const Partition& cgus,
                                  std::expected<std::filesystem::path, std::string> (*resolveVendorRoot)() = nullptr)
    -> std::expected<ProgramLinkDemands, std::string>;
auto CollectProgramLinkDemands(const Program& program, const Partition& cgus,
                               std::filesystem::path (*resolveVendorRoot)() = nullptr) -> ProgramLinkDemands;

// L5.1b: OS system import libraries required by a linked vendored C static
// archive.
auto VendorArchiveSystemLinks(std::string_view vendorLib, std::string_view os) -> std::vector<std::string_view>;
} // namespace Agni
