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

namespace Agni {

namespace fs = std::filesystem;

using cache_internal::HashField;
using cache_internal::kHexSize;
using cache_internal::ParseHex;
using cache_internal::ParseSize;

namespace {
constexpr std::string_view kInputHeader = "crux-input-manifest 1\n";
constexpr std::string_view kInputMacDomain = "crux-input-manifest-mac-1\n";
Digest InputMac(const Digest& secret, std::string_view body) {
  Hasher hasher(secret);
  hasher.Update(kInputMacDomain).Update(body);
  return hasher.GetDigest();
}
void PutField(std::string& out, std::string_view bytes) {
  out += std::to_string(bytes.size());
  out += ':';
  out += bytes;
}
bool ProbeKind(char c) {
  return c == std::to_underlying(InputProbe::Kind::Exists) ||
         c == std::to_underlying(InputProbe::Kind::Regular) ||
         c == std::to_underlying(InputProbe::Kind::Directory) ||
         c == std::to_underlying(InputProbe::Kind::Canonical) ||
         c == std::to_underlying(InputProbe::Kind::WeaklyCanonical) ||
         c == std::to_underlying(InputProbe::Kind::Equivalent) ||
         c == std::to_underlying(InputProbe::Kind::DirListing);
}
// Strict reader over the authenticated body: every token is consumed exactly or
// the whole manifest is refused.
struct InputReader {
  std::string_view rest;
  bool ReadLiteral(std::string_view text) {
    if (!rest.starts_with(text)) {
      return false;
    }
    rest.remove_prefix(text.size());
    return true;
  }
  std::optional<Digest> ReadDigest() {
    if (rest.size() < kHexSize) {
      return std::nullopt;
    }
    auto value = ParseHex(rest.substr(0, kHexSize));
    rest.remove_prefix(kHexSize);
    return value;
  }
  // A decimal (parse_size grammar) ended by `end`.
  std::optional<uint64_t> ReadNumber(char end) {
    const auto stop = rest.find(end);
    if (stop == std::string_view::npos) {
      return std::nullopt;
    }
    auto value = ParseSize(rest.substr(0, stop));
    rest.remove_prefix(stop + 1);
    return value;
  }
  std::optional<std::string> ReadField() {
    const auto size = ReadNumber(':');
    if (!size || *size > rest.size()) {
      return std::nullopt;
    }
    std::string value(rest.substr(0, static_cast<size_t>(*size)));
    rest.remove_prefix(static_cast<size_t>(*size));
    return value;
  }
};
}  // namespace

size_t InputManifestSizeBound() { return MetadataSizeLimit(); }
Digest InputContext(const Digest& secret,
                    const std::vector<std::string>& fields) {
  Hasher hasher(secret);
  hasher.Update("crux-input-context-1\n");
  HashField(hasher, std::to_string(fields.size()));
  for (const auto& value : fields) {
    HashField(hasher, value);
  }
  return hasher.GetDigest();
}
std::optional<std::string> FormatInputManifest(const Digest& secret,
                                               const InputManifest& manifest,
                                               size_t max_bytes) {
  std::string body;
  const size_t est =
      256 + manifest.files.size() * 144 + manifest.probes.size() * 144;
  body.reserve(std::min(max_bytes, est));
  body += "context " + ToHex(manifest.context) + "\noutput ";
  PutField(body, manifest.output);
  body += "\ncgus " + ToHex(manifest.cgu_manifest) + ' ' +
          std::to_string(manifest.cgu_count) + "\nexe " +
          ToHex(manifest.executable) + '\n';
  for (const auto& file : manifest.files) {
    if (file.size > kObjectSizeLimit) {
      return std::nullopt;
    }
    body +=
        "file " + ToHex(file.digest) + ' ' + std::to_string(file.size) + ' ';
    PutField(body, file.path);
    body += '\n';
    if (body.size() > max_bytes) {
      return std::nullopt;
    }
  }
  for (const auto& probe : manifest.probes) {
    body += "probe ";
    body += static_cast<char>(probe.m_Kind);
    body += ' ';
    PutField(body, probe.m_Path);
    body += ' ';
    PutField(body, probe.m_Other);
    body += ' ';
    PutField(body, probe.m_Result);
    body += '\n';
    if (body.size() > max_bytes) {
      return std::nullopt;
    }
  }
  body += "end\n";
  auto text = std::string(kInputHeader) + "mac " +
              ToHex(InputMac(secret, body)) + '\n' + body;
  if (text.size() > max_bytes || manifest.files.empty() ||
      manifest.cgu_count > kManifestEntryLimit) {
    return std::nullopt;
  }
  return text;
}
std::optional<InputManifest> ParseInputManifest(const Digest& secret,
                                                std::string_view bytes,
                                                size_t max_bytes) {
  if (bytes.size() > max_bytes || !bytes.starts_with(kInputHeader)) {
    return std::nullopt;
  }
  bytes.remove_prefix(kInputHeader.size());
  constexpr std::string_view kMacTag = "mac ";
  if (bytes.size() < kMacTag.size() + kHexSize + 1 ||
      !bytes.starts_with(kMacTag) || bytes[kMacTag.size() + kHexSize] != '\n') {
    return std::nullopt;
  }
  const auto recorded = ParseHex(bytes.substr(kMacTag.size(), kHexSize));
  if (!recorded) {
    return std::nullopt;
  }
  bytes.remove_prefix(kMacTag.size() + kHexSize + 1);
  // Authenticate before parsing: an unauthenticated body is never interpreted.
  if (!DigestEqual(*recorded, InputMac(secret, bytes))) {
    return std::nullopt;
  }
  InputReader in{bytes};
  InputManifest manifest;
  auto context = in.ReadLiteral("context ") ? in.ReadDigest() : std::nullopt;
  if (!context || !in.ReadLiteral("\noutput ")) {
    return std::nullopt;
  }
  auto output = in.ReadField();
  auto cgus =
      output && in.ReadLiteral("\ncgus ") ? in.ReadDigest() : std::nullopt;
  auto count = cgus && in.ReadLiteral(" ") ? in.ReadNumber('\n') : std::nullopt;
  auto executable =
      count && in.ReadLiteral("exe ") ? in.ReadDigest() : std::nullopt;
  if (!executable || !in.ReadLiteral("\n") || *count > kManifestEntryLimit) {
    return std::nullopt;
  }
  manifest.context = *context;
  manifest.output = std::move(*output);
  manifest.cgu_manifest = *cgus;
  manifest.cgu_count = *count;
  manifest.executable = *executable;
  while (in.ReadLiteral("file ")) {
    auto digest = in.ReadDigest();
    auto size =
        digest && in.ReadLiteral(" ") ? in.ReadNumber(' ') : std::nullopt;
    auto path = size ? in.ReadField() : std::nullopt;
    if (!path || !in.ReadLiteral("\n")) {
      return std::nullopt;
    }
    manifest.files.push_back({std::move(*path), *size, *digest});
  }
  if (manifest.files.empty()) {
    return std::nullopt;
  }
  while (in.ReadLiteral("probe ")) {
    if (in.rest.size() < 2 || !ProbeKind(in.rest[0]) || in.rest[1] != ' ') {
      return std::nullopt;
    }
    InputProbe probe;
    probe.m_Kind = static_cast<InputProbe::Kind>(in.rest[0]);
    in.rest.remove_prefix(2);
    auto path = in.ReadField();
    auto other = path && in.ReadLiteral(" ") ? in.ReadField() : std::nullopt;
    auto result = other && in.ReadLiteral(" ") ? in.ReadField() : std::nullopt;
    if (!result || !in.ReadLiteral("\n")) {
      return std::nullopt;
    }
    probe.m_Path = std::move(*path);
    probe.m_Other = std::move(*other);
    probe.m_Result = std::move(*result);
    manifest.probes.push_back(std::move(probe));
  }
  if (!in.ReadLiteral("end\n") || !in.rest.empty()) {
    return std::nullopt;
  }
  return manifest;
}
std::optional<InputManifest> ReadInputManifest(const Digest& secret,
                                               const fs::path& file,
                                               size_t max_bytes) {
  const auto read = ReadBounded(file, max_bytes);
  if (read.m_Status != BoundedRead::Status::Ok) {
    return std::nullopt;
  }
  return ParseInputManifest(secret, read.m_Text, max_bytes);
}

}  // namespace Agni
