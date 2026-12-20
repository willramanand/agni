#ifndef AGNI_SRC_DRIVER_LINK_DEMANDS_H_
#define AGNI_SRC_DRIVER_LINK_DEMANDS_H_

#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace Agni {
struct Program;
struct Partition;

// L5.1b: strictly valid `@link::library` library identifier:
// ASCII alphanumeric, `_`, `-`, or `.` only; non-empty; max length
// `max_link_library_name` (128); never starts with `-` or `.`, never ends with
// `.`, never contains `..` (no flags/path traversal).
bool ValidDeclaredLinkLibrary(std::string_view name);

// L5.1b: validate all `@link::library` annotations across `program.units` (must
// attach to an `extern C fn` or `extern C let / var`, names valid, distinct
// count per module and per program bounded by `max_link_libraries`). Records
// `E0801` on the offending unit (and propagates to unit 0) and returns false.
bool ValidateDeclaredLinkLibraries(const Program& program);

struct ProgramLinkDemands {
  std::vector<std::string> vendor_needed;
  std::vector<std::string> system_links;
};

// L5.1b: derive vendor archives and system libraries from reached `extern C`
// declarations in `cgus` (plus test-only `AGNI_INTERNAL_VENDOR_LINKS` fixture
// overrides on loaded units). Resolve the optional vendor root lazily, only for
// unmarked library names.
[[nodiscard]] std::expected<ProgramLinkDemands, std::string>
TryCollectProgramLinkDemands(
    const Program& program, const Partition& cgus,
    std::expected<std::filesystem::path, std::string> (*resolve_vendor_root)() =
        nullptr);
ProgramLinkDemands CollectProgramLinkDemands(
    const Program& program, const Partition& cgus,
    std::filesystem::path (*resolve_vendor_root)() = nullptr);

// L5.1b: OS system import libraries required by a linked vendored C static
// archive.
std::vector<std::string_view> VendorArchiveSystemLinks(
    std::string_view vendor_lib, std::string_view os);
}  // namespace Agni

#endif  // AGNI_SRC_DRIVER_LINK_DEMANDS_H_
