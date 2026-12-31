#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace Agni
{

inline constexpr std::uint8_t k_ElfClass64 = 2;
inline constexpr std::uint8_t k_ElfData2Lsb = 1;
inline constexpr std::uint16_t k_ElfTypeRel = 1;
inline constexpr std::uint16_t k_ElfTypeExec = 2;
inline constexpr std::uint16_t k_ElfTypeDyn = 3;
inline constexpr std::uint16_t k_ElfMachineX64 = 62;
inline constexpr std::uint16_t k_ElfMachineAArch64 = 183;

struct ElfInfo
{
    bool m_IsElf = false;
    std::uint8_t m_Class = 0;
    std::uint8_t m_Data = 0;
    std::uint16_t m_Type = 0;
    std::uint16_t m_Machine = 0;
    bool m_HasPtInterp = false;
    std::string m_Interpreter;
    bool m_HasGnuBuildId = false;
    bool m_HasDtFlags1Pie = false;
    std::vector<std::string> m_Needed;
    std::string m_Soname;
    std::vector<std::string> m_Runpaths;
};

struct ArchiveMemberArch
{
    std::string m_Name;
    std::uint16_t m_Machine = 0;
    std::uint8_t m_Class = 0;
    std::uint8_t m_Data = 0;
    bool m_IsElfObject = false;
    bool m_IsCoffObject = false;
    bool m_IsBitcode = false;
    bool m_IsNestedArchive = false;
    std::size_t m_Offset = 0;
    std::size_t m_Size = 0;
};

struct ElfValidationExpectations
{
    // "executable", "test", "shared", "reloadable", "object".
    std::string m_ProductKind;
    std::uint16_t m_ExpectedMachine = k_ElfMachineAArch64;
    // Empty = do not require exact interpreter spelling (still requires PT_INTERP for executables).
    std::string m_ExpectedInterpreter;
    // Empty = do not require exact SONAME spelling (still requires DT_SONAME for shared libs).
    std::string m_ExpectedSoname;
    bool m_RequireBuildId = false;
    bool m_RequirePie = true;
    bool m_ForbidAbsoluteRunpath = true;
    // Extra substrings forbidden in DT_NEEDED, DT_SONAME, DT_RUNPATH/DT_RPATH, PT_INTERP.
    std::vector<std::string> m_ForbiddenSubstrings;
};

[[nodiscard]]
auto ElfMachineName(std::uint16_t machine) -> std::string_view;

[[nodiscard]]
auto ElfMachineForArch(std::string_view arch) -> std::uint16_t;

[[nodiscard]]
auto IsElfArchiveBytes(std::string_view bytes) -> bool;

[[nodiscard]]
auto InspectElf(std::string_view bytes) -> std::expected<ElfInfo, std::string>;

[[nodiscard]]
auto InspectElfArchiveMembers(std::string_view bytes) -> std::expected<std::vector<ArchiveMemberArch>, std::string>;

[[nodiscard]]
auto ValidateElfArtifact(std::string_view bytes, const ElfValidationExpectations& expected)
    -> std::expected<ElfInfo, std::string>;

[[nodiscard]]
auto ValidateArchiveMachine(std::string_view bytes, std::uint16_t expectedMachine, std::string_view archiveLabel,
                            bool rejectNested = true) -> std::expected<std::size_t, std::string>;

[[nodiscard]]
auto ValidateInputObjectsMachine(const std::vector<std::string>& inputs, std::uint16_t expectedMachine)
    -> std::expected<void, std::string>;

// Flattens any `!<arch>\n` inputs into individual extracted object files inside
// `extractDir` (deterministic sequential names), validating each object and archive
// member matches `expectedMachine`. Rejects nested opaque archives and linker flags
// other than `--whole-archive` / `--no-whole-archive` (which are stripped for `llvm-ar`).
[[nodiscard]]
auto FlattenArchiveInputs(const std::vector<std::string>& inputs, const std::filesystem::path& extractDir,
                          std::uint16_t expectedMachine) -> std::expected<std::vector<std::string>, std::string>;

} // namespace Agni
