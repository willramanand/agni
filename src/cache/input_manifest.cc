#include "cache/input_manifest.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/digest.h"
#include "cache/manifest.h"
#include "cache/record_fields.h"
#include "hash.hpp"
#include "platform/files.h"
#include "source/input_probe.h"
#include "source/source_limits.h"

namespace crux {

namespace fs = std::filesystem;

using cache_internal::field;
using cache_internal::hex_size;
using cache_internal::parse_hex;
using cache_internal::parse_size;

namespace {
constexpr std::string_view input_header = "crux-input-manifest 1\n";
constexpr std::string_view input_mac_domain = "crux-input-manifest-mac-1\n";
Digest input_mac(const Digest& secret, std::string_view body) {
  Hasher hasher(secret);
  hasher.update(input_mac_domain).update(body);
  return hasher.digest();
}
void put_field(std::string& out, std::string_view bytes) {
  out += std::to_string(bytes.size());
  out += ':';
  out += bytes;
}
bool probe_kind(char c) {
  return c == InputProbe::Exists || c == InputProbe::Regular ||
         c == InputProbe::Directory || c == InputProbe::Canonical ||
         c == InputProbe::WeaklyCanonical || c == InputProbe::Equivalent ||
         c == InputProbe::DirListing;
}
// Strict reader over the authenticated body: every token is consumed exactly or
// the whole manifest is refused.
struct InputReader {
  std::string_view rest;
  bool literal(std::string_view text) {
    if (!rest.starts_with(text)) {
      return false;
    }
    rest.remove_prefix(text.size());
    return true;
  }
  std::optional<Digest> hex() {
    if (rest.size() < hex_size) {
      return std::nullopt;
    }
    auto value = parse_hex(rest.substr(0, hex_size));
    rest.remove_prefix(hex_size);
    return value;
  }
  // A decimal (parse_size grammar) ended by `end`.
  std::optional<uint64_t> number(char end) {
    const auto stop = rest.find(end);
    if (stop == std::string_view::npos) {
      return std::nullopt;
    }
    auto value = parse_size(rest.substr(0, stop));
    rest.remove_prefix(stop + 1);
    return value;
  }
  std::optional<std::string> field() {
    const auto size = number(':');
    if (!size || *size > rest.size()) {
      return std::nullopt;
    }
    std::string value(rest.substr(0, static_cast<size_t>(*size)));
    rest.remove_prefix(static_cast<size_t>(*size));
    return value;
  }
};
}  // namespace

size_t input_manifest_size_bound() { return metadata_size_limit(); }
Digest input_context(const Digest& secret,
                     const std::vector<std::string>& fields) {
  Hasher hasher(secret);
  hasher.update("crux-input-context-1\n");
  field(hasher, std::to_string(fields.size()));
  for (const auto& value : fields) {
    field(hasher, value);
  }
  return hasher.digest();
}
std::optional<std::string> format_input_manifest(const Digest& secret,
                                                 const InputManifest& manifest,
                                                 size_t max_bytes) {
  std::string body;
  const size_t est =
      256 + manifest.files.size() * 144 + manifest.probes.size() * 144;
  body.reserve(std::min(max_bytes, est));
  body += "context " + to_hex(manifest.context) + "\noutput ";
  put_field(body, manifest.output);
  body += "\ncgus " + to_hex(manifest.cgu_manifest) + ' ' +
          std::to_string(manifest.cgu_count) + "\nexe " +
          to_hex(manifest.executable) + '\n';
  for (const auto& file : manifest.files) {
    if (file.size > object_size_limit) {
      return std::nullopt;
    }
    body +=
        "file " + to_hex(file.digest) + ' ' + std::to_string(file.size) + ' ';
    put_field(body, file.path);
    body += '\n';
    if (body.size() > max_bytes) {
      return std::nullopt;
    }
  }
  for (const auto& probe : manifest.probes) {
    body += "probe ";
    body += static_cast<char>(probe.kind);
    body += ' ';
    put_field(body, probe.path);
    body += ' ';
    put_field(body, probe.other);
    body += ' ';
    put_field(body, probe.result);
    body += '\n';
    if (body.size() > max_bytes) {
      return std::nullopt;
    }
  }
  body += "end\n";
  auto text = std::string(input_header) + "mac " +
              to_hex(input_mac(secret, body)) + '\n' + body;
  if (text.size() > max_bytes || manifest.files.empty() ||
      manifest.cgu_count > manifest_entry_limit) {
    return std::nullopt;
  }
  return text;
}
std::optional<InputManifest> parse_input_manifest(const Digest& secret,
                                                  std::string_view bytes,
                                                  size_t max_bytes) {
  if (bytes.size() > max_bytes || !bytes.starts_with(input_header)) {
    return std::nullopt;
  }
  bytes.remove_prefix(input_header.size());
  constexpr std::string_view mac_tag = "mac ";
  if (bytes.size() < mac_tag.size() + hex_size + 1 ||
      !bytes.starts_with(mac_tag) || bytes[mac_tag.size() + hex_size] != '\n') {
    return std::nullopt;
  }
  const auto recorded = parse_hex(bytes.substr(mac_tag.size(), hex_size));
  if (!recorded) {
    return std::nullopt;
  }
  bytes.remove_prefix(mac_tag.size() + hex_size + 1);
  // Authenticate before parsing: an unauthenticated body is never interpreted.
  if (!DigestEqual(*recorded, input_mac(secret, bytes))) {
    return std::nullopt;
  }
  InputReader in{bytes};
  InputManifest manifest;
  auto context = in.literal("context ") ? in.hex() : std::nullopt;
  if (!context || !in.literal("\noutput ")) {
    return std::nullopt;
  }
  auto output = in.field();
  auto cgus = output && in.literal("\ncgus ") ? in.hex() : std::nullopt;
  auto count = cgus && in.literal(" ") ? in.number('\n') : std::nullopt;
  auto executable = count && in.literal("exe ") ? in.hex() : std::nullopt;
  if (!executable || !in.literal("\n") || *count > manifest_entry_limit) {
    return std::nullopt;
  }
  manifest.context = *context;
  manifest.output = std::move(*output);
  manifest.cgu_manifest = *cgus;
  manifest.cgu_count = *count;
  manifest.executable = *executable;
  while (in.literal("file ")) {
    auto digest = in.hex();
    auto size = digest && in.literal(" ") ? in.number(' ') : std::nullopt;
    auto path = size ? in.field() : std::nullopt;
    if (!path || !in.literal("\n")) {
      return std::nullopt;
    }
    manifest.files.push_back({std::move(*path), *size, *digest});
  }
  if (manifest.files.empty()) {
    return std::nullopt;
  }
  while (in.literal("probe ")) {
    if (in.rest.size() < 2 || !probe_kind(in.rest[0]) || in.rest[1] != ' ') {
      return std::nullopt;
    }
    InputProbe probe;
    probe.kind = static_cast<InputProbe::Kind>(in.rest[0]);
    in.rest.remove_prefix(2);
    auto path = in.field();
    auto other = path && in.literal(" ") ? in.field() : std::nullopt;
    auto result = other && in.literal(" ") ? in.field() : std::nullopt;
    if (!result || !in.literal("\n")) {
      return std::nullopt;
    }
    probe.path = std::move(*path);
    probe.other = std::move(*other);
    probe.result = std::move(*result);
    manifest.probes.push_back(std::move(probe));
  }
  if (!in.literal("end\n") || !in.rest.empty()) {
    return std::nullopt;
  }
  return manifest;
}
std::optional<InputManifest> read_input_manifest(const Digest& secret,
                                                 const fs::path& file,
                                                 size_t max_bytes) {
  try {
    const auto read = ReadBounded(file, max_bytes);
    if (read.status != BoundedRead::kOk) {
      return std::nullopt;
    }
    return parse_input_manifest(secret, read.text, max_bytes);
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

}  // namespace crux
