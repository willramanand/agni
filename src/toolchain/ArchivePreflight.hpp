#pragma once

// Bounded archive preflight validator operating BEFORE any extraction writes to disk.
// Supports streaming entry-list checks plus pure-C++ ZIP (including ZIP64) and POSIX
// ustar/PAX/GNU tar inspection with zero external dependencies.

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Agni::Toolchain
{

enum class ArchiveErrorReason
{
    InvalidFormat,
    CompressedSizeLimit,
    ExpandedSizeLimit,
    EntryCountLimit,
    FileSizeLimit,
    PathLengthLimit,
    PathDepthLimit,
    UnsupportedEntryType,
    InvalidPath,
    DuplicateEntry,
    CaseCollision,
    FileDirectoryConflict,
    MissingEnclosingRoot,
    MultipleEnclosingRoots,
    EncryptedEntry,
    TruncatedArchive,
    IoError,
};

struct ArchiveError
{
    ArchiveErrorReason m_Reason = ArchiveErrorReason::InvalidFormat;
    std::string m_Message;
    std::string m_EntryPath;
};

struct ArchiveLimits
{
    uint64_t m_MaxCompressedBytes = uint64_t{2} * 1024 * 1024 * 1024;
    uint64_t m_MaxExpandedBytes = uint64_t{8} * 1024 * 1024 * 1024;
    uint64_t m_MaxEntryCount = 200000;
    uint64_t m_MaxFileBytes = uint64_t{1} * 1024 * 1024 * 1024;
    size_t m_MaxPathLength = 240;
    size_t m_MaxPathDepth = 24;
    bool m_SingleEnclosingRoot = true;
};

enum class ArchiveEntryKind
{
    RegularFile,
    Directory,
    Symlink,
    Hardlink,
    CharDevice,
    BlockDevice,
    Fifo,
    Special,
};

struct ArchiveEntryMeta
{
    std::string m_Path;
    ArchiveEntryKind m_Kind = ArchiveEntryKind::RegularFile;
    uint64_t m_UncompressedBytes = 0;
    uint64_t m_CompressedBytes = 0;
    bool m_Encrypted = false;
    bool m_HasPosixMode = false;
    uint32_t m_PosixMode = 0;
};

struct ArchivePreflightReport
{
    uint64_t m_CompressedBytes = 0;
    uint64_t m_ExpandedBytes = 0;
    uint64_t m_EntryCount = 0;
    uint64_t m_FileCount = 0;
    uint64_t m_DirectoryCount = 0;
    std::string m_EnclosingRoot;
    // Canonical forward-slash relative paths for validated regular files.
    std::vector<std::string> m_ValidatedPaths;
};

class ArchivePreflightValidator
{
public:
    explicit ArchivePreflightValidator(const ArchiveLimits& limits = {}) noexcept;

    [[nodiscard]]
    auto CheckCompressedSize(uint64_t compressedBytes) -> std::expected<void, ArchiveError>;

    [[nodiscard]]
    auto AddEntry(const ArchiveEntryMeta& entry) -> std::expected<void, ArchiveError>;

    [[nodiscard]]
    auto Finalize() const -> std::expected<ArchivePreflightReport, ArchiveError>;

private:
    ArchiveLimits m_Limits{};
    uint64_t m_CompressedBytes = 0;
    uint64_t m_ExpandedBytes = 0;
    uint64_t m_EntryCount = 0;
    uint64_t m_FileCount = 0;
    uint64_t m_DirectoryCount = 0;
    std::string m_EnclosingRoot;
    std::set<std::string, std::less<>> m_ExactPaths;
    std::set<std::string, std::less<>> m_FoldedPaths;
    std::set<std::string, std::less<>> m_FoldedFiles;
    std::set<std::string, std::less<>> m_FoldedDirs;
    std::map<std::string, std::string, std::less<>> m_FoldedDirOriginal;
    std::vector<std::string> m_ValidatedFiles;
};

// Validates an in-memory sequence of archive entries without touching disk.
[[nodiscard]]
auto PreflightArchiveEntries(std::span<const ArchiveEntryMeta> entries, uint64_t compressedBytes = 0,
                             const ArchiveLimits& limits = {}) -> std::expected<ArchivePreflightReport, ArchiveError>;

// Parses and preflights a ZIP (including ZIP64) archive buffer via EOCD + Central Directory
// plus local file header sanity checks. Never extracts or writes to disk.
[[nodiscard]]
auto PreflightZipBuffer(std::span<const uint8_t> zipBytes, const ArchiveLimits& limits = {})
    -> std::expected<ArchivePreflightReport, ArchiveError>;

// Parses and preflights a POSIX ustar / PAX / GNU tar archive buffer.
// Never extracts or writes to disk.
[[nodiscard]]
auto PreflightTarBuffer(std::span<const uint8_t> tarBytes, const ArchiveLimits& limits = {})
    -> std::expected<ArchivePreflightReport, ArchiveError>;

// Bounded-memory file preflight helpers (never load full archive payload into RAM).
[[nodiscard]]
auto PreflightZipFile(const std::filesystem::path& path, const ArchiveLimits& limits = {})
    -> std::expected<ArchivePreflightReport, ArchiveError>;

[[nodiscard]]
auto PreflightTarFile(const std::filesystem::path& path, const ArchiveLimits& limits = {})
    -> std::expected<ArchivePreflightReport, ArchiveError>;

} // namespace Agni::Toolchain
