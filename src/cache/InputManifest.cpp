#include <utility>

#include "cache/InputManifest.hpp"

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
constexpr std::string_view k_InputHeader = "crux-input-manifest 1\n";
constexpr std::string_view k_InputMacDomain = "crux-input-manifest-mac-1\n";
auto InputMac(const Digest& secret, std::string_view body) -> Digest
{
    Hasher hasher(secret);
    hasher.Update(k_InputMacDomain).Update(body);
    return hasher.GetDigest();
}
void PutField(std::string& out, std::string_view bytes)
{
    out += std::to_string(bytes.size());
    out += ':';
    out += bytes;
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
struct InputReader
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
    // A decimal (parse_size grammar) ended by `end`.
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

auto InputManifestSizeBound() -> size_t
{
    return MetadataSizeLimit();
}
auto InputContext(const Digest& secret, const std::vector<std::string>& fields) -> Digest
{
    Hasher hasher(secret);
    hasher.Update("crux-input-context-1\n");
    HashField(hasher, std::to_string(fields.size()));
    for (const auto& value : fields)
    {
        HashField(hasher, value);
    }
    return hasher.GetDigest();
}
auto FormatInputManifest(const Digest& secret, const InputManifest& manifest, size_t maxBytes)
    -> std::optional<std::string>
{
    std::string body;
    const size_t k_Est = 256 + manifest.m_Files.size() * 144 + manifest.m_Probes.size() * 144;
    body.reserve(std::min(maxBytes, k_Est));
    body += "context " + ToHex(manifest.m_Context) + "\noutput ";
    PutField(body, manifest.m_Output);
    body += "\ncgus " + ToHex(manifest.m_CguManifest) + ' ' + std::to_string(manifest.m_CguCount) + "\nexe " +
            ToHex(manifest.m_Executable) + '\n';
    for (const auto& file : manifest.m_Files)
    {
        if (file.m_Size > k_ObjectSizeLimit)
        {
            return std::nullopt;
        }
        body += "file " + ToHex(file.m_Digest) + ' ' + std::to_string(file.m_Size) + ' ';
        PutField(body, file.m_Path);
        body += '\n';
        if (body.size() > maxBytes)
        {
            return std::nullopt;
        }
    }
    for (const auto& probe : manifest.m_Probes)
    {
        body += "probe ";
        body += static_cast<char>(probe.m_Kind);
        body += ' ';
        PutField(body, probe.m_Path);
        body += ' ';
        PutField(body, probe.m_Other);
        body += ' ';
        PutField(body, probe.m_Result);
        body += '\n';
        if (body.size() > maxBytes)
        {
            return std::nullopt;
        }
    }
    body += "end\n";
    auto text = std::string(k_InputHeader) + "mac " + ToHex(InputMac(secret, body)) + '\n' + body;
    if (text.size() > maxBytes || manifest.m_Files.empty() || manifest.m_CguCount > k_ManifestEntryLimit)
    {
        return std::nullopt;
    }
    return text;
}
auto ParseInputManifest(const Digest& secret, std::string_view bytes, size_t maxBytes) -> std::optional<InputManifest>
{
    if (bytes.size() > maxBytes || !bytes.starts_with(k_InputHeader))
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_InputHeader.size());
    constexpr std::string_view k_MacTag = "mac ";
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
    if (!DigestEqual(*k_Recorded, InputMac(secret, bytes)))
    {
        return std::nullopt;
    }
    InputReader in{bytes};
    InputManifest manifest;
    auto context = in.ReadLiteral("context ") ? in.ReadDigest() : std::nullopt;
    if (!context || !in.ReadLiteral("\noutput "))
    {
        return std::nullopt;
    }
    auto output = in.ReadField();
    auto cgus = output && in.ReadLiteral("\ncgus ") ? in.ReadDigest() : std::nullopt;
    auto count = cgus && in.ReadLiteral(" ") ? in.ReadNumber('\n') : std::nullopt;
    auto executable = count && in.ReadLiteral("exe ") ? in.ReadDigest() : std::nullopt;
    if (!executable || !in.ReadLiteral("\n") || *count > k_ManifestEntryLimit)
    {
        return std::nullopt;
    }
    manifest.m_Context = *context;
    manifest.m_Output = std::move(*output);
    manifest.m_CguManifest = *cgus;
    manifest.m_CguCount = *count;
    manifest.m_Executable = *executable;
    while (in.ReadLiteral("file "))
    {
        auto digest = in.ReadDigest();
        auto size = digest && in.ReadLiteral(" ") ? in.ReadNumber(' ') : std::nullopt;
        auto path = size ? in.ReadField() : std::nullopt;
        if (!path || !in.ReadLiteral("\n"))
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
auto ReadInputManifest(const Digest& secret, const Fs::path& file, size_t maxBytes) -> std::optional<InputManifest>
{
    const auto k_Read = ReadBounded(file, maxBytes);
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        return std::nullopt;
    }
    return ParseInputManifest(secret, k_Read.m_Text, maxBytes);
}

} // namespace Agni
