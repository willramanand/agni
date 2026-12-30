#include "cache/CheckManifest.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/InputManifest.hpp"
#include "cache/Manifest.hpp"
#include "cache/RecordFields.hpp"
#include "platform/Files.hpp"
#include "platform/InputLimits.hpp"
#include "source/InputProbe.hpp"

namespace Agni
{

namespace Fs = std::filesystem;

using CacheInternal::HashField;
using CacheInternal::k_HexSize;
using CacheInternal::ParseHex;
using CacheInternal::ParseSize;

namespace
{

constexpr std::string_view k_CheckHeader = "agni-check-manifest 1\n";
constexpr std::string_view k_CheckMacDomain = "agni-check-manifest-mac-1\n";
constexpr std::string_view k_CheckContextDomain = "agni-check-context-1\n";
constexpr std::string_view k_CheckPolicyDomain = "agni-check-policy-1\n";
constexpr std::string_view k_MacTag = "mac ";

auto CheckMac(const Digest& secret, std::string_view body) -> Digest
{
    Hasher hasher(secret);
    hasher.Update(k_CheckMacDomain).Update(body);
    return hasher.GetDigest();
}

auto HashDomainFields(const Digest& secret, std::string_view domain, const std::vector<std::string>& fields) -> Digest
{
    Hasher hasher(secret);
    hasher.Update(domain);
    HashField(hasher, std::to_string(fields.size()));
    for (const auto& value : fields)
    {
        HashField(hasher, value);
    }
    return hasher.GetDigest();
}

auto TryPutField(std::string& out, std::string_view bytes, size_t maxBytes) -> bool
{
    const auto k_LenText = std::to_string(bytes.size());
    if (out.size() > maxBytes || maxBytes - out.size() < k_LenText.size() + 1)
    {
        return false;
    }
    if (maxBytes - out.size() - k_LenText.size() - 1 < bytes.size())
    {
        return false;
    }
    out += k_LenText;
    out += ':';
    out += bytes;
    return true;
}

auto ProbeKind(char c) -> bool
{
    return c == std::to_underlying(InputProbe::Kind::Exists) || c == std::to_underlying(InputProbe::Kind::Regular) ||
           c == std::to_underlying(InputProbe::Kind::Directory) ||
           c == std::to_underlying(InputProbe::Kind::Canonical) ||
           c == std::to_underlying(InputProbe::Kind::WeaklyCanonical) ||
           c == std::to_underlying(InputProbe::Kind::Equivalent) ||
           c == std::to_underlying(InputProbe::Kind::DirListing);
}

// Strict reader over the authenticated body: every token is consumed exactly or
// the whole manifest is refused.
struct CheckReader
{
    std::string_view m_Rest;

    auto ReadLiteral(std::string_view text) -> bool
    {
        if (!m_Rest.starts_with(text))
        {
            return false;
        }
        m_Rest.remove_prefix(text.size());
        return true;
    }

    auto ReadDigest() -> std::optional<Digest>
    {
        if (m_Rest.size() < k_HexSize)
        {
            return std::nullopt;
        }
        auto value = ParseHex(m_Rest.substr(0, k_HexSize));
        m_Rest.remove_prefix(k_HexSize);
        return value;
    }

    // A decimal (ParseSize grammar) ended by `end`.
    auto ReadNumber(char end) -> std::optional<uint64_t>
    {
        const auto k_Stop = m_Rest.find(end);
        if (k_Stop == std::string_view::npos)
        {
            return std::nullopt;
        }
        auto value = ParseSize(m_Rest.substr(0, k_Stop));
        m_Rest.remove_prefix(k_Stop + 1);
        return value;
    }

    auto ReadField() -> std::optional<std::string>
    {
        const auto k_Size = ReadNumber(':');
        if (!k_Size || *k_Size > m_Rest.size())
        {
            return std::nullopt;
        }
        std::string value(m_Rest.substr(0, static_cast<size_t>(*k_Size)));
        m_Rest.remove_prefix(static_cast<size_t>(*k_Size));
        return value;
    }
};

} // namespace

auto CheckManifestSizeBound() -> size_t
{
    return MetadataSizeLimit();
}

auto CheckContextDigest(const Digest& secret, const std::vector<std::string>& fields) -> Digest
{
    return HashDomainFields(secret, k_CheckContextDomain, fields);
}

auto CheckPolicyDigest(const Digest& secret, const std::vector<std::string>& fields) -> Digest
{
    return HashDomainFields(secret, k_CheckPolicyDomain, fields);
}

auto FormatCheckManifest(const Digest& secret, const CheckManifest& manifest, size_t maxBytes)
    -> std::optional<std::string>
{
    if (!manifest.m_CompleteSuccess || manifest.m_Files.empty())
    {
        return std::nullopt;
    }

    constexpr size_t k_HeaderAndMacSize = k_CheckHeader.size() + k_MacTag.size() + k_HexSize + 1;
    if (maxBytes < k_HeaderAndMacSize)
    {
        return std::nullopt;
    }
    const size_t k_BodyLimit = maxBytes - k_HeaderAndMacSize;

    std::string body;
    constexpr size_t k_LineEstimate = 144;
    const size_t k_ReserveCap = std::min(k_BodyLimit, k_MetadataSizeCeiling);
    const size_t k_MaxLines = k_ReserveCap / k_LineEstimate;
    const size_t k_FileEst = std::min(manifest.m_Files.size(), k_MaxLines);
    const size_t k_ProbeEst = std::min(manifest.m_Probes.size(), k_MaxLines - k_FileEst);
    const size_t k_Est = std::min(k_ReserveCap, size_t{256} + (k_FileEst + k_ProbeEst) * k_LineEstimate);
    body.reserve(k_Est);

    body += "context ";
    body += ToHex(manifest.m_Context);
    body += "\npolicy ";
    body += ToHex(manifest.m_Policy);
    body += "\ncomplete 1\n";
    if (body.size() > k_BodyLimit)
    {
        return std::nullopt;
    }

    const std::string* previousPath = nullptr;
    for (const auto& file : manifest.m_Files)
    {
        if (file.m_Size > k_ObjectSizeLimit)
        {
            return std::nullopt;
        }
        if (previousPath != nullptr && file.m_Path <= *previousPath)
        {
            return std::nullopt;
        }
        previousPath = &file.m_Path;

        const auto k_SizeText = std::to_string(file.m_Size);
        if (k_BodyLimit - body.size() < 5 + k_HexSize + 1 + k_SizeText.size() + 1)
        {
            return std::nullopt;
        }
        body += "file ";
        body += ToHex(file.m_Digest);
        body += ' ';
        body += k_SizeText;
        body += ' ';
        if (!TryPutField(body, file.m_Path, k_BodyLimit))
        {
            return std::nullopt;
        }
        if (body.size() >= k_BodyLimit)
        {
            return std::nullopt;
        }
        body += '\n';
    }

    for (const auto& probe : manifest.m_Probes)
    {
        const char k_Kind = std::to_underlying(probe.m_Kind);
        if (!ProbeKind(k_Kind))
        {
            return std::nullopt;
        }
        if (k_BodyLimit - body.size() < 9)
        {
            return std::nullopt;
        }
        body += "probe ";
        body += k_Kind;
        body += ' ';
        if (!TryPutField(body, probe.m_Path, k_BodyLimit))
        {
            return std::nullopt;
        }
        if (body.size() >= k_BodyLimit)
        {
            return std::nullopt;
        }
        body += ' ';
        if (!TryPutField(body, probe.m_Other, k_BodyLimit))
        {
            return std::nullopt;
        }
        if (body.size() >= k_BodyLimit)
        {
            return std::nullopt;
        }
        body += ' ';
        if (!TryPutField(body, probe.m_Result, k_BodyLimit))
        {
            return std::nullopt;
        }
        if (body.size() >= k_BodyLimit)
        {
            return std::nullopt;
        }
        body += '\n';
    }

    constexpr std::string_view k_EndLine = "end\n";
    if (k_BodyLimit - body.size() < k_EndLine.size())
    {
        return std::nullopt;
    }
    body += k_EndLine;

    std::string text;
    text.reserve(k_HeaderAndMacSize + body.size());
    text += k_CheckHeader;
    text += k_MacTag;
    text += ToHex(CheckMac(secret, body));
    text += '\n';
    text += body;
    return text;
}

auto ParseCheckManifest(const Digest& secret, std::string_view bytes, size_t maxBytes) -> std::optional<CheckManifest>
{
    if (bytes.size() > maxBytes || !bytes.starts_with(k_CheckHeader))
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_CheckHeader.size());

    if (bytes.size() < k_MacTag.size() + k_HexSize + 1 || !bytes.starts_with(k_MacTag) ||
        bytes[k_MacTag.size() + k_HexSize] != '\n')
    {
        return std::nullopt;
    }
    const auto k_Recorded = ParseHex(bytes.substr(k_MacTag.size(), k_HexSize));
    if (!k_Recorded)
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_MacTag.size() + k_HexSize + 1);

    // Authenticate before parsing: an unauthenticated body is never interpreted.
    if (!DigestEqual(*k_Recorded, CheckMac(secret, bytes)))
    {
        return std::nullopt;
    }

    CheckReader in{bytes};
    CheckManifest manifest;

    auto context = in.ReadLiteral("context ") ? in.ReadDigest() : std::nullopt;
    auto policy = context && in.ReadLiteral("\npolicy ") ? in.ReadDigest() : std::nullopt;
    if (!policy || !in.ReadLiteral("\ncomplete 1\n"))
    {
        return std::nullopt;
    }
    manifest.m_Context = *context;
    manifest.m_Policy = *policy;
    manifest.m_CompleteSuccess = true;

    while (in.ReadLiteral("file "))
    {
        auto digest = in.ReadDigest();
        auto size = digest && in.ReadLiteral(" ") ? in.ReadNumber(' ') : std::nullopt;
        auto path = size ? in.ReadField() : std::nullopt;
        if (!path || !in.ReadLiteral("\n"))
        {
            return std::nullopt;
        }
        if (!manifest.m_Files.empty() && *path <= manifest.m_Files.back().m_Path)
        {
            return std::nullopt;
        }
        manifest.m_Files.push_back({std::move(*path), *size, *digest});
    }
    if (manifest.m_Files.empty())
    {
        return std::nullopt;
    }

    while (in.ReadLiteral("probe "))
    {
        if (in.m_Rest.size() < 2 || !ProbeKind(in.m_Rest[0]) || in.m_Rest[1] != ' ')
        {
            return std::nullopt;
        }
        InputProbe probe;
        probe.m_Kind = static_cast<InputProbe::Kind>(in.m_Rest[0]);
        in.m_Rest.remove_prefix(2);
        auto path = in.ReadField();
        auto other = path && in.ReadLiteral(" ") ? in.ReadField() : std::nullopt;
        auto result = other && in.ReadLiteral(" ") ? in.ReadField() : std::nullopt;
        if (!result || !in.ReadLiteral("\n"))
        {
            return std::nullopt;
        }
        probe.m_Path = std::move(*path);
        probe.m_Other = std::move(*other);
        probe.m_Result = std::move(*result);
        manifest.m_Probes.push_back(std::move(probe));
    }

    if (!in.ReadLiteral("end\n") || !in.m_Rest.empty())
    {
        return std::nullopt;
    }
    return manifest;
}

auto ReadCheckManifest(const Digest& secret, const Fs::path& file, size_t maxBytes) -> std::optional<CheckManifest>
{
    const auto k_Read = ReadBounded(file, maxBytes);
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        return std::nullopt;
    }
    return ParseCheckManifest(secret, k_Read.m_Text, maxBytes);
}

} // namespace Agni
