#include "toolchain/ArchivePreflight.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "target/TargetSdkManifest.hpp"

namespace Agni::Toolchain
{
namespace
{

constexpr uint32_t k_ZipLocalHeaderSig = 0x04034b50U;
constexpr uint32_t k_ZipCentralHeaderSig = 0x02014b50U;
constexpr uint32_t k_ZipEocdSig = 0x06054b50U;
constexpr uint32_t k_Zip64EocdSig = 0x06064b50U;
constexpr uint32_t k_Zip64LocatorSig = 0x07064b50U;
constexpr uint16_t k_Zip64ExtraTag = 0x0001U;

constexpr size_t k_ZipEocdMinSize = 22U;
constexpr size_t k_ZipMaxCommentSize = 65535U;
constexpr size_t k_Zip64LocatorSize = 20U;
constexpr size_t k_Zip64EocdMinSize = 56U;
constexpr size_t k_ZipCentralHeaderMinSize = 46U;
constexpr size_t k_ZipLocalHeaderMinSize = 30U;

constexpr size_t k_TarBlockSize = 512U;
constexpr uint64_t k_MaxTarMetaBytes = 64U * 1024U;

[[nodiscard]]
auto MakeArchiveError(ArchiveErrorReason reason, std::string message, std::string_view entryPath = {})
    -> std::unexpected<ArchiveError>
{
    return std::unexpected(ArchiveError{reason, std::move(message), std::string(entryPath)});
}

[[nodiscard]]
auto ReadLe16(std::span<const uint8_t> data, size_t offset) noexcept -> uint16_t
{
    return static_cast<uint16_t>(static_cast<uint16_t>(data[offset]) |
                                 (static_cast<uint16_t>(data[offset + 1U]) << 8U));
}

[[nodiscard]]
auto ReadLe32(std::span<const uint8_t> data, size_t offset) noexcept -> uint32_t
{
    return static_cast<uint32_t>(data[offset]) | (static_cast<uint32_t>(data[offset + 1U]) << 8U) |
           (static_cast<uint32_t>(data[offset + 2U]) << 16U) | (static_cast<uint32_t>(data[offset + 3U]) << 24U);
}

[[nodiscard]]
auto ReadLe64(std::span<const uint8_t> data, size_t offset) noexcept -> uint64_t
{
    return static_cast<uint64_t>(ReadLe32(data, offset)) | (static_cast<uint64_t>(ReadLe32(data, offset + 4U)) << 32U);
}

[[nodiscard]]
auto CountPathSegments(std::string_view path) noexcept -> size_t
{
    if (path.empty())
    {
        return 0;
    }
    return 1U + static_cast<size_t>(std::count(path.begin(), path.end(), '/'));
}

[[nodiscard]]
auto FirstSegment(std::string_view path) noexcept -> std::string_view
{
    const size_t k_Slash = path.find('/');
    return k_Slash == std::string_view::npos ? path : path.substr(0, k_Slash);
}

[[nodiscard]]
auto ClassifyPosixMode(uint32_t mode) noexcept -> std::optional<ArchiveEntryKind>
{
    const uint32_t k_Type = mode & 0xF000U;
    switch (k_Type)
    {
    case 0x0000U:
        return std::nullopt;
    case 0x8000U:
        return ArchiveEntryKind::RegularFile;
    case 0x4000U:
        return ArchiveEntryKind::Directory;
    case 0xA000U:
        return ArchiveEntryKind::Symlink;
    case 0x2000U:
        return ArchiveEntryKind::CharDevice;
    case 0x6000U:
        return ArchiveEntryKind::BlockDevice;
    case 0x1000U:
        return ArchiveEntryKind::Fifo;
    default:
        return ArchiveEntryKind::Special;
    }
}

[[nodiscard]]
auto EntryKindName(ArchiveEntryKind kind) noexcept -> const char*
{
    switch (kind)
    {
    case ArchiveEntryKind::RegularFile:
        return "regular file";
    case ArchiveEntryKind::Directory:
        return "directory";
    case ArchiveEntryKind::Symlink:
        return "symlink";
    case ArchiveEntryKind::Hardlink:
        return "hardlink";
    case ArchiveEntryKind::CharDevice:
        return "character device";
    case ArchiveEntryKind::BlockDevice:
        return "block device";
    case ArchiveEntryKind::Fifo:
        return "fifo";
    case ArchiveEntryKind::Special:
        return "special entry";
    }
    return "special entry";
}

[[nodiscard]]
auto ValidateEntryPath(std::string_view rawPath, ArchiveEntryKind kind, const ArchiveLimits& limits)
    -> std::expected<std::string, ArchiveError>
{
    if (rawPath.find('\0') != std::string_view::npos)
    {
        return MakeArchiveError(ArchiveErrorReason::InvalidPath, "archive entry path contains NUL byte", rawPath);
    }
    std::string_view normalized = rawPath;
    if (kind == ArchiveEntryKind::Directory && normalized.size() > 1U && normalized.back() == '/')
    {
        normalized.remove_suffix(1U);
    }
    if (normalized.size() > limits.m_MaxPathLength)
    {
        return MakeArchiveError(ArchiveErrorReason::PathLengthLimit,
                                "archive entry path exceeds max length " + std::to_string(limits.m_MaxPathLength),
                                rawPath);
    }
    const auto k_Validated = ValidateSdkRelativePath(normalized);
    if (!k_Validated)
    {
        return MakeArchiveError(ArchiveErrorReason::InvalidPath, k_Validated.error().m_Message, rawPath);
    }
    const size_t k_Depth = CountPathSegments(*k_Validated);
    if (k_Depth > limits.m_MaxPathDepth)
    {
        return MakeArchiveError(ArchiveErrorReason::PathDepthLimit,
                                "archive entry depth " + std::to_string(k_Depth) + " exceeds max depth " +
                                    std::to_string(limits.m_MaxPathDepth),
                                rawPath);
    }
    return *k_Validated;
}

[[nodiscard]]
auto CheckZipEntryOffsetBounds(uint64_t offset, uint64_t totalSize, uint64_t need) noexcept -> bool
{
    return offset <= totalSize && need <= totalSize - offset;
}

[[nodiscard]]
auto ParseZip64CentralExtra(std::span<const uint8_t> extra, uint64_t& uncompressedSize, uint64_t& compressedSize,
                            uint64_t& localHeaderOffset, bool needUncomp, bool needComp, bool needOffset)
    -> std::expected<void, ArchiveError>
{
    size_t pos = 0;
    while (pos + 4U <= extra.size())
    {
        const uint16_t k_Tag = ReadLe16(extra, pos);
        const uint16_t k_Len = ReadLe16(extra, pos + 2U);
        pos += 4U;
        if (k_Len > extra.size() - pos)
        {
            return MakeArchiveError(ArchiveErrorReason::InvalidFormat, "ZIP extra field truncated");
        }
        if (k_Tag == k_Zip64ExtraTag)
        {
            size_t fieldPos = pos;
            const size_t k_FieldEnd = pos + k_Len;
            if (needUncomp)
            {
                if (fieldPos + 8U > k_FieldEnd)
                {
                    return MakeArchiveError(ArchiveErrorReason::InvalidFormat,
                                            "ZIP64 extra field missing uncompressed size");
                }
                uncompressedSize = ReadLe64(extra, fieldPos);
                fieldPos += 8U;
            }
            if (needComp)
            {
                if (fieldPos + 8U > k_FieldEnd)
                {
                    return MakeArchiveError(ArchiveErrorReason::InvalidFormat,
                                            "ZIP64 extra field missing compressed size");
                }
                compressedSize = ReadLe64(extra, fieldPos);
                fieldPos += 8U;
            }
            if (needOffset)
            {
                if (fieldPos + 8U > k_FieldEnd)
                {
                    return MakeArchiveError(ArchiveErrorReason::InvalidFormat,
                                            "ZIP64 extra field missing local header offset");
                }
                localHeaderOffset = ReadLe64(extra, fieldPos);
            }
            return {};
        }
        pos += k_Len;
    }
    if (needUncomp || needComp || needOffset)
    {
        return MakeArchiveError(ArchiveErrorReason::InvalidFormat,
                                "ZIP central entry uses 0xFFFFFFFF sentinel without ZIP64 extra field");
    }
    return {};
}

[[nodiscard]]
auto ParseTarString(std::span<const uint8_t> field) -> std::string
{
    const auto k_It = std::find(field.begin(), field.end(), uint8_t{0});
    return std::string(reinterpret_cast<const char*>(field.data()), static_cast<size_t>(k_It - field.begin()));
}

[[nodiscard]]
auto ParseTarUint(std::span<const uint8_t> field) -> std::expected<uint64_t, ArchiveError>
{
    if (field.empty())
    {
        return uint64_t{0};
    }
    // GNU base-256 positive integer encoding.
    if ((field[0] & 0x80U) != 0U)
    {
        if ((field[0] & 0x40U) != 0U)
        {
            return MakeArchiveError(ArchiveErrorReason::InvalidFormat, "tar header contains negative base-256 integer");
        }
        uint64_t value = field[0] & 0x3FU;
        for (size_t i = 1U; i < field.size(); ++i)
        {
            if (value > (std::numeric_limits<uint64_t>::max() >> 8U))
            {
                return MakeArchiveError(ArchiveErrorReason::InvalidFormat, "tar base-256 integer overflow");
            }
            value = (value << 8U) | field[i];
        }
        return value;
    }

    size_t start = 0;
    while (start < field.size() && (field[start] == ' ' || field[start] == '\0'))
    {
        ++start;
    }
    size_t end = start;
    while (end < field.size() && field[end] != ' ' && field[end] != '\0')
    {
        ++end;
    }
    if (start == end)
    {
        return uint64_t{0};
    }
    uint64_t value = 0;
    for (size_t i = start; i < end; ++i)
    {
        const uint8_t k_Byte = field[i];
        if (k_Byte < '0' || k_Byte > '7')
        {
            return MakeArchiveError(ArchiveErrorReason::InvalidFormat, "tar header contains invalid octal digit");
        }
        if (value > (std::numeric_limits<uint64_t>::max() >> 3U))
        {
            return MakeArchiveError(ArchiveErrorReason::InvalidFormat, "tar octal integer overflow");
        }
        value = (value << 3U) | static_cast<uint64_t>(k_Byte - '0');
    }
    return value;
}

[[nodiscard]]
auto IsAllZeroBlock(std::span<const uint8_t> block) noexcept -> bool
{
    return std::all_of(block.begin(), block.end(), [](uint8_t b) { return b == 0U; });
}

[[nodiscard]]
auto VerifyTarChecksum(std::span<const uint8_t> header) -> std::expected<void, ArchiveError>
{
    const auto k_Expected = ParseTarUint(header.subspan(148U, 8U));
    if (!k_Expected)
    {
        return MakeArchiveError(ArchiveErrorReason::InvalidFormat, "tar header checksum field is invalid");
    }
    uint64_t unsignedSum = 0;
    int64_t signedSum = 0;
    for (size_t i = 0; i < k_TarBlockSize; ++i)
    {
        const uint8_t k_Byte = (i >= 148U && i < 156U) ? static_cast<uint8_t>(' ') : header[i];
        unsignedSum += k_Byte;
        signedSum += static_cast<int8_t>(k_Byte);
    }
    if (*k_Expected != unsignedSum && static_cast<int64_t>(*k_Expected) != signedSum)
    {
        return MakeArchiveError(ArchiveErrorReason::InvalidFormat, "tar header checksum mismatch");
    }
    return {};
}

struct PaxOverrides
{
    std::optional<std::string> m_Path;
    std::optional<std::string> m_LinkPath;
    std::optional<uint64_t> m_Size;
};

[[nodiscard]]
auto ParsePaxRecords(std::string_view payload, PaxOverrides& out, const ArchiveLimits& limits)
    -> std::expected<void, ArchiveError>
{
    size_t pos = 0;
    while (pos < payload.size())
    {
        const size_t k_Space = payload.find(' ', pos);
        if (k_Space == std::string_view::npos || k_Space == pos)
        {
            return MakeArchiveError(ArchiveErrorReason::InvalidFormat, "malformed PAX extended header record");
        }
        size_t recordLen = 0;
        const auto [k_Ptr, k_Ec] =
            std::from_chars(payload.data() + pos, payload.data() + k_Space, recordLen);
        if (k_Ec != std::errc{} || k_Ptr != payload.data() + k_Space || recordLen == 0 ||
            recordLen > payload.size() - pos)
        {
            return MakeArchiveError(ArchiveErrorReason::InvalidFormat, "invalid PAX extended header record length");
        }
        const std::string_view k_Record = payload.substr(pos, recordLen);
        pos += recordLen;
        if (k_Record.back() != '\n')
        {
            return MakeArchiveError(ArchiveErrorReason::InvalidFormat, "PAX record missing trailing newline");
        }
        const size_t k_BodyStart = (k_Space - (pos - recordLen)) + 1U;
        if (k_BodyStart >= k_Record.size())
        {
            return MakeArchiveError(ArchiveErrorReason::InvalidFormat, "PAX record missing key=value body");
        }
        const std::string_view k_Body = k_Record.substr(k_BodyStart, k_Record.size() - k_BodyStart - 1U);
        const size_t k_Eq = k_Body.find('=');
        if (k_Eq == std::string_view::npos)
        {
            return MakeArchiveError(ArchiveErrorReason::InvalidFormat, "PAX record missing '=' delimiter");
        }
        const std::string_view k_Key = k_Body.substr(0, k_Eq);
        const std::string_view k_Value = k_Body.substr(k_Eq + 1U);
        if (k_Key == "path")
        {
            if (k_Value.size() > limits.m_MaxPathLength + 2U)
            {
                return MakeArchiveError(ArchiveErrorReason::PathLengthLimit, "PAX path exceeds max length", k_Value);
            }
            out.m_Path = std::string(k_Value);
        }
        else if (k_Key == "linkpath")
        {
            out.m_LinkPath = std::string(k_Value);
        }
        else if (k_Key == "size")
        {
            uint64_t parsedSize = 0;
            const auto [k_NumEnd, k_NumEc] =
                std::from_chars(k_Value.data(), k_Value.data() + k_Value.size(), parsedSize);
            if (k_NumEc != std::errc{} || k_NumEnd != k_Value.data() + k_Value.size())
            {
                return MakeArchiveError(ArchiveErrorReason::InvalidFormat, "invalid PAX size value");
            }
            out.m_Size = parsedSize;
        }
    }
    return {};
}

[[nodiscard]]
auto MapTarTypeFlag(uint8_t typeFlag) noexcept -> ArchiveEntryKind
{
    switch (typeFlag)
    {
    case '0':
    case '\0':
        return ArchiveEntryKind::RegularFile;
    case '1':
        return ArchiveEntryKind::Hardlink;
    case '2':
        return ArchiveEntryKind::Symlink;
    case '3':
        return ArchiveEntryKind::CharDevice;
    case '4':
        return ArchiveEntryKind::BlockDevice;
    case '5':
        return ArchiveEntryKind::Directory;
    case '6':
        return ArchiveEntryKind::Fifo;
    default:
        return ArchiveEntryKind::Special;
    }
}

[[nodiscard]]
auto RoundUpTarBlock(uint64_t size) -> std::expected<uint64_t, ArchiveError>
{
    if (size > std::numeric_limits<uint64_t>::max() - (k_TarBlockSize - 1U))
    {
        return MakeArchiveError(ArchiveErrorReason::FileSizeLimit, "tar entry size overflows block alignment");
    }
    return ((size + (k_TarBlockSize - 1U)) / k_TarBlockSize) * k_TarBlockSize;
}

template <typename ReadChunkFn>
auto PreflightZipGeneric(uint64_t fileSize, const ArchiveLimits& limits, ReadChunkFn&& readAt)
    -> std::expected<ArchivePreflightReport, ArchiveError>
{
    ArchivePreflightValidator validator(limits);
    if (const auto k_Ok = validator.CheckCompressedSize(fileSize); !k_Ok)
    {
        return std::unexpected(k_Ok.error());
    }
    if (fileSize < k_ZipEocdMinSize)
    {
        return MakeArchiveError(ArchiveErrorReason::TruncatedArchive, "ZIP archive shorter than EOCD record");
    }

    const uint64_t k_TailLen = std::min<uint64_t>(fileSize, k_ZipMaxCommentSize + k_ZipEocdMinSize);
    const uint64_t k_TailOffset = fileSize - k_TailLen;
    std::vector<uint8_t> tail;
    if (const auto k_Ok = readAt(k_TailOffset, static_cast<size_t>(k_TailLen), tail); !k_Ok)
    {
        return std::unexpected(k_Ok.error());
    }

    std::optional<size_t> eocdTailPos;
    for (size_t i = tail.size() - k_ZipEocdMinSize + 1U; i-- > 0;)
    {
        if (ReadLe32(tail, i) == k_ZipEocdSig)
        {
            const uint16_t k_CommentLen = ReadLe16(tail, i + 20U);
            if (i + k_ZipEocdMinSize + k_CommentLen == tail.size())
            {
                eocdTailPos = i;
                break;
            }
        }
    }
    if (!eocdTailPos)
    {
        return MakeArchiveError(ArchiveErrorReason::InvalidFormat, "ZIP end-of-central-directory record not found");
    }

    const uint16_t k_DiskNo = ReadLe16(tail, *eocdTailPos + 4U);
    const uint16_t k_CdDiskNo = ReadLe16(tail, *eocdTailPos + 6U);
    uint64_t cdEntriesDisk = ReadLe16(tail, *eocdTailPos + 8U);
    uint64_t cdEntriesTotal = ReadLe16(tail, *eocdTailPos + 10U);
    uint64_t cdSize = ReadLe32(tail, *eocdTailPos + 12U);
    uint64_t cdOffset = ReadLe32(tail, *eocdTailPos + 16U);

    if (k_DiskNo != 0U || k_CdDiskNo != 0U)
    {
        return MakeArchiveError(ArchiveErrorReason::InvalidFormat, "multi-disk ZIP archives are not supported");
    }

    if (cdEntriesDisk == 0xFFFFU || cdEntriesTotal == 0xFFFFU || cdSize == 0xFFFFFFFFU || cdOffset == 0xFFFFFFFFU)
    {
        if (*eocdTailPos < k_Zip64LocatorSize)
        {
            return MakeArchiveError(ArchiveErrorReason::InvalidFormat,
                                    "ZIP64 sentinel present without ZIP64 EOCD locator");
        }
        const size_t k_LocPos = *eocdTailPos - k_Zip64LocatorSize;
        if (ReadLe32(tail, k_LocPos) != k_Zip64LocatorSig)
        {
            return MakeArchiveError(ArchiveErrorReason::InvalidFormat, "invalid ZIP64 EOCD locator signature");
        }
        const uint32_t k_LocDisk = ReadLe32(tail, k_LocPos + 4U);
        const uint64_t k_Zip64EocdOffset = ReadLe64(tail, k_LocPos + 8U);
        const uint32_t k_TotalDisks = ReadLe32(tail, k_LocPos + 16U);
        if (k_LocDisk != 0U || k_TotalDisks != 1U)
        {
            return MakeArchiveError(ArchiveErrorReason::InvalidFormat, "multi-disk ZIP64 archives are not supported");
        }
        if (!CheckZipEntryOffsetBounds(k_Zip64EocdOffset, fileSize, k_Zip64EocdMinSize))
        {
            return MakeArchiveError(ArchiveErrorReason::TruncatedArchive, "ZIP64 EOCD offset out of bounds");
        }
        std::vector<uint8_t> z64;
        if (const auto k_Ok = readAt(k_Zip64EocdOffset, k_Zip64EocdMinSize, z64); !k_Ok)
        {
            return std::unexpected(k_Ok.error());
        }
        if (ReadLe32(z64, 0U) != k_Zip64EocdSig)
        {
            return MakeArchiveError(ArchiveErrorReason::InvalidFormat, "invalid ZIP64 EOCD signature");
        }
        cdEntriesDisk = ReadLe64(z64, 24U);
        cdEntriesTotal = ReadLe64(z64, 32U);
        cdSize = ReadLe64(z64, 40U);
        cdOffset = ReadLe64(z64, 48U);
    }

    if (cdEntriesDisk != cdEntriesTotal)
    {
        return MakeArchiveError(ArchiveErrorReason::InvalidFormat, "ZIP central directory entry count mismatch");
    }
    if (cdEntriesTotal > limits.m_MaxEntryCount)
    {
        return MakeArchiveError(ArchiveErrorReason::EntryCountLimit,
                                "ZIP entry count " + std::to_string(cdEntriesTotal) + " exceeds limit " +
                                    std::to_string(limits.m_MaxEntryCount));
    }
    if (!CheckZipEntryOffsetBounds(cdOffset, fileSize, cdSize))
    {
        return MakeArchiveError(ArchiveErrorReason::TruncatedArchive, "ZIP central directory extends beyond archive");
    }
    const uint64_t k_MaxCdBytes =
        std::min<uint64_t>(limits.m_MaxCompressedBytes, uint64_t{256} * 1024 * 1024);
    if (cdSize > k_MaxCdBytes)
    {
        return MakeArchiveError(ArchiveErrorReason::CompressedSizeLimit,
                                "ZIP central directory exceeds bounded metadata limit");
    }

    std::vector<uint8_t> cd;
    if (const auto k_Ok = readAt(cdOffset, static_cast<size_t>(cdSize), cd); !k_Ok)
    {
        return std::unexpected(k_Ok.error());
    }

    size_t pos = 0;
    for (uint64_t index = 0; index < cdEntriesTotal; ++index)
    {
        if (cd.size() - pos < k_ZipCentralHeaderMinSize)
        {
            return MakeArchiveError(ArchiveErrorReason::TruncatedArchive,
                                    "truncated ZIP central directory header");
        }
        const std::span<const uint8_t> k_Hdr(cd.data() + pos, k_ZipCentralHeaderMinSize);
        if (ReadLe32(k_Hdr, 0U) != k_ZipCentralHeaderSig)
        {
            return MakeArchiveError(ArchiveErrorReason::InvalidFormat,
                                    "invalid ZIP central directory entry signature");
        }
        const uint16_t k_VersionMadeBy = ReadLe16(k_Hdr, 4U);
        (void)k_VersionMadeBy;
        const uint16_t k_Flags = ReadLe16(k_Hdr, 8U);
        const uint16_t k_Method = ReadLe16(k_Hdr, 10U);
        uint64_t compSize = ReadLe32(k_Hdr, 20U);
        uint64_t uncompSize = ReadLe32(k_Hdr, 24U);
        const uint16_t k_NameLen = ReadLe16(k_Hdr, 28U);
        const uint16_t k_ExtraLen = ReadLe16(k_Hdr, 30U);
        const uint16_t k_CommentLen = ReadLe16(k_Hdr, 32U);
        const uint32_t k_ExternalAttrs = ReadLe32(k_Hdr, 38U);
        uint64_t localOffset = ReadLe32(k_Hdr, 42U);

        pos += k_ZipCentralHeaderMinSize;
        if (static_cast<uint64_t>(k_NameLen) + k_ExtraLen + k_CommentLen > cd.size() - pos)
        {
            return MakeArchiveError(ArchiveErrorReason::TruncatedArchive,
                                    "truncated ZIP central directory variable fields");
        }
        const std::string_view k_Name(reinterpret_cast<const char*>(cd.data() + pos), k_NameLen);
        pos += k_NameLen;
        const std::span<const uint8_t> k_Extra(cd.data() + pos, k_ExtraLen);
        pos += k_ExtraLen + k_CommentLen;

        const bool k_NeedUncomp = uncompSize == 0xFFFFFFFFU;
        const bool k_NeedComp = compSize == 0xFFFFFFFFU;
        const bool k_NeedOffset = localOffset == 0xFFFFFFFFU;
        if (k_NeedUncomp || k_NeedComp || k_NeedOffset)
        {
            if (const auto k_Ok =
                    ParseZip64CentralExtra(k_Extra, uncompSize, compSize, localOffset, k_NeedUncomp, k_NeedComp,
                                           k_NeedOffset);
                !k_Ok)
            {
                return std::unexpected(k_Ok.error());
            }
        }

        if (!CheckZipEntryOffsetBounds(localOffset, cdOffset, k_ZipLocalHeaderMinSize))
        {
            return MakeArchiveError(ArchiveErrorReason::TruncatedArchive,
                                    "ZIP local file header offset out of bounds", k_Name);
        }
        // Verify local file header consistency to prevent parser-differential spoofing.
        std::vector<uint8_t> lfh;
        if (const auto k_Ok = readAt(localOffset, k_ZipLocalHeaderMinSize, lfh); !k_Ok)
        {
            return std::unexpected(k_Ok.error());
        }
        if (ReadLe32(lfh, 0U) != k_ZipLocalHeaderSig)
        {
            return MakeArchiveError(ArchiveErrorReason::InvalidFormat, "invalid ZIP local file header signature",
                                    k_Name);
        }
        const uint16_t k_LfhFlags = ReadLe16(lfh, 6U);
        const uint16_t k_LfhMethod = ReadLe16(lfh, 8U);
        uint64_t lfhCompSize = ReadLe32(lfh, 18U);
        uint64_t lfhUncompSize = ReadLe32(lfh, 22U);
        const uint16_t k_LfhNameLen = ReadLe16(lfh, 26U);
        const uint16_t k_LfhExtraLen = ReadLe16(lfh, 28U);
        if ((k_LfhFlags & 0x0001U) != (k_Flags & 0x0001U))
        {
            return MakeArchiveError(ArchiveErrorReason::InvalidFormat,
                                    "ZIP encryption flag mismatch between local and central headers", k_Name);
        }
        if (k_LfhMethod != k_Method)
        {
            return MakeArchiveError(ArchiveErrorReason::InvalidFormat,
                                    "ZIP compression method mismatch between local and central headers", k_Name);
        }
        if (k_LfhNameLen != k_NameLen ||
            !CheckZipEntryOffsetBounds(localOffset + k_ZipLocalHeaderMinSize, cdOffset,
                                       static_cast<uint64_t>(k_LfhNameLen) + k_LfhExtraLen))
        {
            return MakeArchiveError(ArchiveErrorReason::InvalidFormat,
                                    "ZIP local header variable fields exceed bounds or mismatch central header",
                                    k_Name);
        }
        const bool k_HasDataDescriptor = (k_LfhFlags & 0x0008U) != 0U;
        if (!k_HasDataDescriptor && (lfhUncompSize == 0xFFFFFFFFU || lfhCompSize == 0xFFFFFFFFU))
        {
            std::vector<uint8_t> lfhExtra;
            if (const auto k_Ok =
                    readAt(localOffset + k_ZipLocalHeaderMinSize + k_LfhNameLen, k_LfhExtraLen, lfhExtra);
                !k_Ok)
            {
                return std::unexpected(k_Ok.error());
            }
            uint64_t dummyOff = 0;
            if (const auto k_Ok = ParseZip64CentralExtra(lfhExtra, lfhUncompSize, lfhCompSize, dummyOff,
                                                          lfhUncompSize == 0xFFFFFFFFU, lfhCompSize == 0xFFFFFFFFU,
                                                          false);
                !k_Ok)
            {
                return std::unexpected(k_Ok.error());
            }
        }
        if (!k_HasDataDescriptor && (lfhCompSize != compSize || lfhUncompSize != uncompSize))
        {
            return MakeArchiveError(ArchiveErrorReason::InvalidFormat,
                                    "ZIP size mismatch between local and central headers", k_Name);
        }
        const uint64_t k_PayloadStart =
            localOffset + k_ZipLocalHeaderMinSize + k_LfhNameLen + k_LfhExtraLen;
        if (!CheckZipEntryOffsetBounds(k_PayloadStart, cdOffset, compSize))
        {
            return MakeArchiveError(ArchiveErrorReason::TruncatedArchive,
                                    "ZIP local file payload extends beyond central directory", k_Name);
        }
        std::vector<uint8_t> lfhNameBytes;
        if (const auto k_Ok = readAt(localOffset + k_ZipLocalHeaderMinSize, k_LfhNameLen, lfhNameBytes); !k_Ok)
        {
            return std::unexpected(k_Ok.error());
        }
        const std::string_view k_LfhName(reinterpret_cast<const char*>(lfhNameBytes.data()), lfhNameBytes.size());
        if (k_LfhName != k_Name)
        {
            return MakeArchiveError(ArchiveErrorReason::InvalidFormat,
                                    "ZIP filename mismatch between local and central headers", k_Name);
        }

        if ((k_ExternalAttrs & 0x0400U) != 0U)
        {
            return MakeArchiveError(ArchiveErrorReason::UnsupportedEntryType,
                                    "ZIP entry carries Windows reparse point attribute (forbidden)", k_Name);
        }

        ArchiveEntryMeta meta;
        meta.m_Path = std::string(k_Name);
        meta.m_CompressedBytes = compSize;
        meta.m_UncompressedBytes = uncompSize;
        meta.m_Encrypted = (k_Flags & 0x0001U) != 0U;
        const bool k_EndsWithSlash = !k_Name.empty() && k_Name.back() == '/';
        const uint32_t k_PosixMode = k_ExternalAttrs >> 16U;
        if (const auto k_ModeKind = ClassifyPosixMode(k_PosixMode))
        {
            meta.m_HasPosixMode = true;
            meta.m_PosixMode = k_PosixMode;
            meta.m_Kind = *k_ModeKind;
        }
        else
        {
            const bool k_DosDir = (k_ExternalAttrs & 0x10U) != 0U;
            meta.m_Kind = (k_EndsWithSlash || k_DosDir) ? ArchiveEntryKind::Directory : ArchiveEntryKind::RegularFile;
        }

        if (const auto k_Ok = validator.AddEntry(meta); !k_Ok)
        {
            return std::unexpected(k_Ok.error());
        }
    }

    if (pos != cd.size())
    {
        return MakeArchiveError(ArchiveErrorReason::InvalidFormat,
                                "ZIP central directory contains unexpected trailing bytes");
    }
    return validator.Finalize();
}

template <typename ReadBlockFn, typename SkipFn>
auto PreflightTarGeneric(uint64_t fileSize, const ArchiveLimits& limits, ReadBlockFn&& readExact, SkipFn&& skipBytes)
    -> std::expected<ArchivePreflightReport, ArchiveError>
{
    ArchivePreflightValidator validator(limits);
    if (const auto k_Ok = validator.CheckCompressedSize(fileSize); !k_Ok)
    {
        return std::unexpected(k_Ok.error());
    }
    if (fileSize == 0U || (fileSize % k_TarBlockSize) != 0U)
    {
        return MakeArchiveError(ArchiveErrorReason::TruncatedArchive,
                                "tar archive size is empty or not a multiple of 512 bytes");
    }

    uint64_t offset = 0;
    std::optional<std::string> pendingLongName;
    std::optional<std::string> pendingLongLink;
    PaxOverrides pendingPax;
    PaxOverrides globalPax;
    bool sawHeader = false;
    bool sawEof = false;

    while (offset < fileSize)
    {
        std::vector<uint8_t> header;
        if (const auto k_Ok = readExact(offset, k_TarBlockSize, header); !k_Ok)
        {
            return std::unexpected(k_Ok.error());
        }
        offset += k_TarBlockSize;

        if (IsAllZeroBlock(header))
        {
            if (sawEof)
            {
                // Trailing zero padding blocks are permitted by POSIX/GNU tar.
                continue;
            }
            sawEof = true;
            continue;
        }
        if (sawEof)
        {
            return MakeArchiveError(ArchiveErrorReason::InvalidFormat,
                                    "tar archive contains unexpected data after end-of-archive block");
        }
        if (const auto k_Ok = VerifyTarChecksum(header); !k_Ok)
        {
            return std::unexpected(k_Ok.error());
        }
        sawHeader = true;

        const std::string_view k_Magic(reinterpret_cast<const char*>(header.data() + 257U), 6U);
        const bool k_IsUstar = k_Magic == std::string_view("ustar\0", 6U) || k_Magic == std::string_view("ustar ", 6U);

        std::string rawName = ParseTarString(std::span<const uint8_t>(header.data(), 100U));
        if (k_IsUstar)
        {
            const std::string k_Prefix = ParseTarString(std::span<const uint8_t>(header.data() + 345U, 155U));
            if (!k_Prefix.empty())
            {
                rawName = k_Prefix + "/" + rawName;
            }
        }
        const auto k_ModeParsed = ParseTarUint(std::span<const uint8_t>(header.data() + 100U, 8U));
        if (!k_ModeParsed)
        {
            return std::unexpected(k_ModeParsed.error());
        }
        const auto k_SizeParsed = ParseTarUint(std::span<const uint8_t>(header.data() + 124U, 12U));
        if (!k_SizeParsed)
        {
            return std::unexpected(k_SizeParsed.error());
        }
        uint64_t entrySize = *k_SizeParsed;
        const uint8_t k_TypeFlag = header[156U];

        const auto k_Aligned = RoundUpTarBlock(entrySize);
        if (!k_Aligned)
        {
            return std::unexpected(k_Aligned.error());
        }
        if (*k_Aligned > fileSize - offset)
        {
            return MakeArchiveError(ArchiveErrorReason::TruncatedArchive, "tar entry payload truncated", rawName);
        }

        // Metadata pseudo-headers (GNU longname/longlink, PAX extended headers).
        if (k_TypeFlag == 'L' || k_TypeFlag == 'K' || k_TypeFlag == 'x' || k_TypeFlag == 'g')
        {
            if (entrySize > k_MaxTarMetaBytes)
            {
                return MakeArchiveError(ArchiveErrorReason::FileSizeLimit,
                                        "tar metadata header exceeds 64 KiB bound", rawName);
            }
            std::vector<uint8_t> metaBytes;
            if (entrySize > 0U)
            {
                if (const auto k_Ok = readExact(offset, static_cast<size_t>(entrySize), metaBytes); !k_Ok)
                {
                    return std::unexpected(k_Ok.error());
                }
            }
            if (const auto k_Ok = skipBytes(offset + *k_Aligned); !k_Ok)
            {
                return std::unexpected(k_Ok.error());
            }
            offset += *k_Aligned;

            std::string_view metaView(reinterpret_cast<const char*>(metaBytes.data()), metaBytes.size());
            if (k_TypeFlag == 'L')
            {
                while (!metaView.empty() && metaView.back() == '\0')
                {
                    metaView.remove_suffix(1U);
                }
                pendingLongName = std::string(metaView);
            }
            else if (k_TypeFlag == 'K')
            {
                while (!metaView.empty() && metaView.back() == '\0')
                {
                    metaView.remove_suffix(1U);
                }
                pendingLongLink = std::string(metaView);
            }
            else if (k_TypeFlag == 'x')
            {
                if (const auto k_Ok = ParsePaxRecords(metaView, pendingPax, limits); !k_Ok)
                {
                    return std::unexpected(k_Ok.error());
                }
            }
            else if (k_TypeFlag == 'g')
            {
                if (const auto k_Ok = ParsePaxRecords(metaView, globalPax, limits); !k_Ok)
                {
                    return std::unexpected(k_Ok.error());
                }
            }
            continue;
        }

        if (pendingLongName)
        {
            rawName = std::move(*pendingLongName);
            pendingLongName.reset();
        }
        if (pendingPax.m_Path)
        {
            rawName = std::move(*pendingPax.m_Path);
        }
        else if (globalPax.m_Path)
        {
            rawName = *globalPax.m_Path;
        }
        if (pendingPax.m_Size)
        {
            entrySize = *pendingPax.m_Size;
        }
        else if (globalPax.m_Size)
        {
            entrySize = *globalPax.m_Size;
        }
        const bool k_HasLinkPath =
            pendingLongLink.has_value() || pendingPax.m_LinkPath.has_value() || globalPax.m_LinkPath.has_value();
        pendingLongLink.reset();
        pendingPax = {};

        const auto k_PayloadAligned = RoundUpTarBlock(entrySize);
        if (!k_PayloadAligned || *k_PayloadAligned > fileSize - offset)
        {
            return MakeArchiveError(ArchiveErrorReason::TruncatedArchive, "tar PAX-sized entry payload truncated",
                                    rawName);
        }

        ArchiveEntryMeta meta;
        meta.m_Path = std::move(rawName);
        meta.m_Kind = MapTarTypeFlag(k_TypeFlag);
        if (meta.m_Kind == ArchiveEntryKind::RegularFile && k_HasLinkPath)
        {
            meta.m_Kind = ArchiveEntryKind::Hardlink;
        }
        meta.m_UncompressedBytes = entrySize;
        meta.m_CompressedBytes = entrySize;
        meta.m_HasPosixMode = true;
        meta.m_PosixMode = static_cast<uint32_t>(*k_ModeParsed);

        if (const auto k_Ok = validator.AddEntry(meta); !k_Ok)
        {
            return std::unexpected(k_Ok.error());
        }

        if (const auto k_Ok = skipBytes(offset + *k_PayloadAligned); !k_Ok)
        {
            return std::unexpected(k_Ok.error());
        }
        offset += *k_PayloadAligned;
    }

    if (!sawHeader)
    {
        return MakeArchiveError(ArchiveErrorReason::InvalidFormat, "tar archive contains no entries");
    }
    if (pendingLongName || pendingLongLink || pendingPax.m_Path || pendingPax.m_Size)
    {
        return MakeArchiveError(ArchiveErrorReason::TruncatedArchive,
                                "tar archive ends with dangling extended header");
    }
    return validator.Finalize();
}

} // namespace

ArchivePreflightValidator::ArchivePreflightValidator(const ArchiveLimits& limits) noexcept : m_Limits(limits)
{
}

auto ArchivePreflightValidator::CheckCompressedSize(uint64_t compressedBytes) -> std::expected<void, ArchiveError>
{
    if (compressedBytes > m_Limits.m_MaxCompressedBytes)
    {
        return MakeArchiveError(ArchiveErrorReason::CompressedSizeLimit,
                                "archive compressed size " + std::to_string(compressedBytes) + " exceeds limit " +
                                    std::to_string(m_Limits.m_MaxCompressedBytes));
    }
    m_CompressedBytes = compressedBytes;
    return {};
}

auto ArchivePreflightValidator::AddEntry(const ArchiveEntryMeta& entry) -> std::expected<void, ArchiveError>
{
    if (m_EntryCount >= m_Limits.m_MaxEntryCount)
    {
        return MakeArchiveError(ArchiveErrorReason::EntryCountLimit,
                                "archive entry count exceeds limit " + std::to_string(m_Limits.m_MaxEntryCount),
                                entry.m_Path);
    }
    if (entry.m_Encrypted)
    {
        return MakeArchiveError(ArchiveErrorReason::EncryptedEntry, "encrypted archive entry is forbidden",
                                entry.m_Path);
    }
    if (entry.m_Kind != ArchiveEntryKind::RegularFile && entry.m_Kind != ArchiveEntryKind::Directory)
    {
        return MakeArchiveError(ArchiveErrorReason::UnsupportedEntryType,
                                std::string("archive entry type is forbidden: ") + EntryKindName(entry.m_Kind),
                                entry.m_Path);
    }
    if (entry.m_HasPosixMode)
    {
        if (const auto k_ModeKind = ClassifyPosixMode(entry.m_PosixMode))
        {
            if (*k_ModeKind != ArchiveEntryKind::RegularFile && *k_ModeKind != ArchiveEntryKind::Directory)
            {
                return MakeArchiveError(ArchiveErrorReason::UnsupportedEntryType,
                                        std::string("archive POSIX mode is forbidden: ") + EntryKindName(*k_ModeKind),
                                        entry.m_Path);
            }
            if (*k_ModeKind != entry.m_Kind)
            {
                return MakeArchiveError(ArchiveErrorReason::UnsupportedEntryType,
                                        "archive POSIX mode conflicts with declared entry type", entry.m_Path);
            }
        }
    }

    const auto k_Validated = ValidateEntryPath(entry.m_Path, entry.m_Kind, m_Limits);
    if (!k_Validated)
    {
        return std::unexpected(k_Validated.error());
    }
    const std::string& path = *k_Validated;
    const std::string k_Folded = FoldPathForWindowsCollision(path);

    if (!m_ExactPaths.insert(path).second)
    {
        return MakeArchiveError(ArchiveErrorReason::DuplicateEntry, "duplicate archive entry '" + path + "'", path);
    }
    if (!m_FoldedPaths.insert(k_Folded).second)
    {
        return MakeArchiveError(ArchiveErrorReason::CaseCollision,
                                "archive entry collides under Windows case folding: '" + path + "'", path);
    }

    // Check file/directory prefix conflicts and directory case consistency under case-folded paths.
    if (entry.m_Kind == ArchiveEntryKind::Directory)
    {
        if (m_FoldedFiles.contains(k_Folded))
        {
            return MakeArchiveError(ArchiveErrorReason::FileDirectoryConflict,
                                    "directory conflicts with existing file '" + path + "'", path);
        }
        if (const auto k_DirIt = m_FoldedDirOriginal.find(k_Folded);
            k_DirIt != m_FoldedDirOriginal.end() && k_DirIt->second != path)
        {
            return MakeArchiveError(ArchiveErrorReason::CaseCollision,
                                    "directory collides in case with ancestor '" + k_DirIt->second + "'", path);
        }
        m_FoldedDirs.insert(k_Folded);
        m_FoldedDirOriginal.emplace(k_Folded, path);
    }
    else
    {
        if (m_FoldedDirs.contains(k_Folded))
        {
            return MakeArchiveError(ArchiveErrorReason::FileDirectoryConflict,
                                    "file conflicts with existing directory '" + path + "'", path);
        }
        m_FoldedFiles.insert(k_Folded);
    }

    // Every strict ancestor prefix must not already be a regular file, and must agree on exact case.
    std::string_view origPrefix = path;
    std::string_view foldPrefix = k_Folded;
    while (true)
    {
        const size_t k_Slash = foldPrefix.rfind('/');
        if (k_Slash == std::string_view::npos)
        {
            break;
        }
        origPrefix = origPrefix.substr(0, k_Slash);
        foldPrefix = foldPrefix.substr(0, k_Slash);
        const std::string k_Ancestor(foldPrefix);
        if (m_FoldedFiles.contains(k_Ancestor))
        {
            return MakeArchiveError(ArchiveErrorReason::FileDirectoryConflict,
                                    "archive entry parent conflicts with existing file: '" + path + "'", path);
        }
        if (const auto k_DirIt = m_FoldedDirOriginal.find(k_Ancestor);
            k_DirIt != m_FoldedDirOriginal.end() && k_DirIt->second != origPrefix)
        {
            return MakeArchiveError(ArchiveErrorReason::CaseCollision,
                                    "archive entry ancestor directory collides in case: '" + k_DirIt->second +
                                        "' vs '" + std::string(origPrefix) + "'",
                                    path);
        }
        m_FoldedDirs.insert(k_Ancestor);
        m_FoldedDirOriginal.emplace(k_Ancestor, std::string(origPrefix));
    }

    if (m_Limits.m_SingleEnclosingRoot)
    {
        const std::string_view k_Root = FirstSegment(path);
        const bool k_IsTopLevelFile = (entry.m_Kind == ArchiveEntryKind::RegularFile && path.find('/') == std::string::npos);
        if (k_IsTopLevelFile)
        {
            return MakeArchiveError(ArchiveErrorReason::MissingEnclosingRoot,
                                    "top-level regular file violates single enclosing root: '" + path + "'", path);
        }
        const std::string k_RootFolded = FoldPathForWindowsCollision(k_Root);
        if (m_EnclosingRoot.empty())
        {
            m_EnclosingRoot = std::string(k_Root);
        }
        else if (FoldPathForWindowsCollision(m_EnclosingRoot) != k_RootFolded)
        {
            return MakeArchiveError(ArchiveErrorReason::MultipleEnclosingRoots,
                                    "archive has multiple enclosing roots: '" + m_EnclosingRoot + "' and '" +
                                        std::string(k_Root) + "'",
                                    path);
        }
        else if (m_EnclosingRoot != k_Root)
        {
            return MakeArchiveError(ArchiveErrorReason::CaseCollision,
                                    "archive enclosing root differs in case: '" + m_EnclosingRoot + "' vs '" +
                                        std::string(k_Root) + "'",
                                    path);
        }
    }

    if (entry.m_Kind == ArchiveEntryKind::RegularFile)
    {
        if (entry.m_UncompressedBytes > m_Limits.m_MaxFileBytes)
        {
            return MakeArchiveError(ArchiveErrorReason::FileSizeLimit,
                                    "archive file exceeds per-file limit " + std::to_string(m_Limits.m_MaxFileBytes),
                                    path);
        }
        if (entry.m_UncompressedBytes > m_Limits.m_MaxExpandedBytes - m_ExpandedBytes)
        {
            return MakeArchiveError(ArchiveErrorReason::ExpandedSizeLimit,
                                    "archive expanded size exceeds limit " +
                                        std::to_string(m_Limits.m_MaxExpandedBytes),
                                    path);
        }
        m_ExpandedBytes += entry.m_UncompressedBytes;
        ++m_FileCount;
        m_ValidatedFiles.push_back(path);
    }
    else
    {
        if (entry.m_UncompressedBytes != 0U)
        {
            return MakeArchiveError(ArchiveErrorReason::InvalidFormat,
                                    "directory entry must have zero uncompressed size", path);
        }
        ++m_DirectoryCount;
    }

    ++m_EntryCount;
    return {};
}

auto ArchivePreflightValidator::Finalize() const -> std::expected<ArchivePreflightReport, ArchiveError>
{
    if (m_EntryCount == 0U)
    {
        return MakeArchiveError(ArchiveErrorReason::InvalidFormat, "archive contains no entries");
    }
    if (m_Limits.m_SingleEnclosingRoot && m_EnclosingRoot.empty())
    {
        return MakeArchiveError(ArchiveErrorReason::MissingEnclosingRoot, "archive has no enclosing root directory");
    }
    ArchivePreflightReport report;
    report.m_CompressedBytes = m_CompressedBytes;
    report.m_ExpandedBytes = m_ExpandedBytes;
    report.m_EntryCount = m_EntryCount;
    report.m_FileCount = m_FileCount;
    report.m_DirectoryCount = m_DirectoryCount;
    report.m_EnclosingRoot = m_EnclosingRoot;
    report.m_ValidatedPaths = m_ValidatedFiles;
    return report;
}

auto PreflightArchiveEntries(std::span<const ArchiveEntryMeta> entries, uint64_t compressedBytes,
                             const ArchiveLimits& limits) -> std::expected<ArchivePreflightReport, ArchiveError>
{
    ArchivePreflightValidator validator(limits);
    if (const auto k_Ok = validator.CheckCompressedSize(compressedBytes); !k_Ok)
    {
        return std::unexpected(k_Ok.error());
    }
    for (const auto& entry : entries)
    {
        if (const auto k_Ok = validator.AddEntry(entry); !k_Ok)
        {
            return std::unexpected(k_Ok.error());
        }
    }
    return validator.Finalize();
}

auto PreflightZipBuffer(std::span<const uint8_t> zipBytes, const ArchiveLimits& limits)
    -> std::expected<ArchivePreflightReport, ArchiveError>
{
    return PreflightZipGeneric(zipBytes.size(), limits,
                               [zipBytes](uint64_t offset, size_t count, std::vector<uint8_t>& out)
                                   -> std::expected<void, ArchiveError>
                               {
                                   if (offset > zipBytes.size() || count > zipBytes.size() - offset)
                                   {
                                       return MakeArchiveError(ArchiveErrorReason::TruncatedArchive,
                                                               "ZIP read out of bounds");
                                   }
                                   out.assign(zipBytes.begin() + static_cast<ptrdiff_t>(offset),
                                              zipBytes.begin() + static_cast<ptrdiff_t>(offset + count));
                                   return {};
                               });
}

auto PreflightTarBuffer(std::span<const uint8_t> tarBytes, const ArchiveLimits& limits)
    -> std::expected<ArchivePreflightReport, ArchiveError>
{
    return PreflightTarGeneric(
        tarBytes.size(), limits,
        [tarBytes](uint64_t offset, size_t count, std::vector<uint8_t>& out) -> std::expected<void, ArchiveError>
        {
            if (offset > tarBytes.size() || count > tarBytes.size() - offset)
            {
                return MakeArchiveError(ArchiveErrorReason::TruncatedArchive, "tar read out of bounds");
            }
            out.assign(tarBytes.begin() + static_cast<ptrdiff_t>(offset),
                       tarBytes.begin() + static_cast<ptrdiff_t>(offset + count));
            return {};
        },
        [](uint64_t /*nextOffset*/) -> std::expected<void, ArchiveError> { return {}; });
}

auto PreflightZipFile(const std::filesystem::path& path, const ArchiveLimits& limits)
    -> std::expected<ArchivePreflightReport, ArchiveError>
{
    std::error_code ec;
    const auto k_Status = std::filesystem::symlink_status(path, ec);
    if (ec || !std::filesystem::is_regular_file(k_Status))
    {
        return MakeArchiveError(ArchiveErrorReason::IoError, "archive path is not a regular file", path.string());
    }
    const uint64_t k_FileSize = std::filesystem::file_size(path, ec);
    if (ec)
    {
        return MakeArchiveError(ArchiveErrorReason::IoError, "unable to stat archive file", path.string());
    }
    std::ifstream file(path, std::ios::binary);
    if (!file)
    {
        return MakeArchiveError(ArchiveErrorReason::IoError, "unable to open archive file", path.string());
    }
    return PreflightZipGeneric(k_FileSize, limits,
                               [&file, &path](uint64_t offset, size_t count, std::vector<uint8_t>& out)
                                   -> std::expected<void, ArchiveError>
                               {
                                   if (offset > static_cast<uint64_t>(std::numeric_limits<std::streamoff>::max()))
                                   {
                                       return MakeArchiveError(ArchiveErrorReason::IoError, "seek offset overflow",
                                                               path.string());
                                   }
                                   file.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
                                   if (!file)
                                   {
                                       return MakeArchiveError(ArchiveErrorReason::IoError,
                                                               "failed to seek in ZIP archive", path.string());
                                   }
                                   out.resize(count);
                                   if (count > 0U)
                                   {
                                       file.read(reinterpret_cast<char*>(out.data()),
                                                 static_cast<std::streamsize>(count));
                                       if (!file || static_cast<size_t>(file.gcount()) != count)
                                       {
                                           return MakeArchiveError(ArchiveErrorReason::TruncatedArchive,
                                                                   "failed to read ZIP archive bytes", path.string());
                                       }
                                   }
                                   return {};
                               });
}

auto PreflightTarFile(const std::filesystem::path& path, const ArchiveLimits& limits)
    -> std::expected<ArchivePreflightReport, ArchiveError>
{
    std::error_code ec;
    const auto k_Status = std::filesystem::symlink_status(path, ec);
    if (ec || !std::filesystem::is_regular_file(k_Status))
    {
        return MakeArchiveError(ArchiveErrorReason::IoError, "archive path is not a regular file", path.string());
    }
    const uint64_t k_FileSize = std::filesystem::file_size(path, ec);
    if (ec)
    {
        return MakeArchiveError(ArchiveErrorReason::IoError, "unable to stat archive file", path.string());
    }
    std::ifstream file(path, std::ios::binary);
    if (!file)
    {
        return MakeArchiveError(ArchiveErrorReason::IoError, "unable to open archive file", path.string());
    }
    return PreflightTarGeneric(
        k_FileSize, limits,
        [&file, &path](uint64_t offset, size_t count, std::vector<uint8_t>& out) -> std::expected<void, ArchiveError>
        {
            file.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
            if (!file)
            {
                return MakeArchiveError(ArchiveErrorReason::IoError, "failed to seek in tar archive", path.string());
            }
            out.resize(count);
            if (count > 0U)
            {
                file.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(count));
                if (!file || static_cast<size_t>(file.gcount()) != count)
                {
                    return MakeArchiveError(ArchiveErrorReason::TruncatedArchive, "failed to read tar archive bytes",
                                            path.string());
                }
            }
            return {};
        },
        [&file, &path](uint64_t nextOffset) -> std::expected<void, ArchiveError>
        {
            if (nextOffset > static_cast<uint64_t>(std::numeric_limits<std::streamoff>::max()))
            {
                return MakeArchiveError(ArchiveErrorReason::IoError, "seek offset overflow", path.string());
            }
            file.seekg(static_cast<std::streamoff>(nextOffset), std::ios::beg);
            if (!file)
            {
                return MakeArchiveError(ArchiveErrorReason::IoError, "failed to skip tar entry payload",
                                        path.string());
            }
            return {};
        });
}

} // namespace Agni::Toolchain
