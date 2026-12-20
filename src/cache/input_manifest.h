#ifndef AGNI_SRC_CACHE_INPUT_MANIFEST_H_
#define AGNI_SRC_CACHE_INPUT_MANIFEST_H_

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/digest.h"
#include "source/input_probe.h"

namespace crux {

// D42 / D64 no-op input manifest, one per build request (source, explicit
// output, options):
//   "crux-input-manifest 1\n" "mac <hex64>\n" "context <hex64>\n" "output
//   <field>\n" "cgus <hex64> <count>\n" "exe <hex64>\n" ("file <hex64> <size>
//   <field>\n")+
//   ("probe <kind> <field> <field> <field>\n")* "end\n"
// field = "<decimal length>:<bytes>" (any bytes, newlines included). MAC =
// keyed BLAKE3 of "crux-input-manifest-mac-1\n" + the bytes after the mac line,
// checked in constant time before anything is parsed. The whole file is bounded
// by `max_bytes` (input_manifest_size_bound).
struct InputFile {
  std::string path;
  uint64_t size = 0;
  Digest digest{};  // product_digest of the bytes read
  bool operator==(const InputFile&) const = default;
};
struct InputManifest {
  Digest
      context{};  // input_context: toolchain, environment, options, source plan
  std::string output;     // the executable the build wrote
  Digest cgu_manifest{};  // product_digest of the slot's CGU manifest bytes
  uint64_t cgu_count = 0;
  Digest executable{};             // product_digest of the executable
  std::vector<InputFile> files;    // every source read, the entry first
  std::vector<InputProbe> probes;  // in the order the frontend made them
  bool operator==(const InputManifest&) const = default;
};
// D64: the input manifest read / write bound: the metadata limit (256 MiB; the
// test-only AGNI_INTERNAL_METADATA_LIMIT lowers it). A manifest grows with the
// program (one line per source and probe, ~3 probes per import), so a fixed
// small bound would end no-op builds for large programs; memory stays
// proportional to the file actually read (read_bounded), and the MAC is checked
// before any parsing. A program whose manifest would exceed it writes none.
size_t input_manifest_size_bound();
// Keyed digest of the build context fields (length-prefixed,
// "crux-input-context-1").
Digest input_context(const Digest& secret,
                     const std::vector<std::string>& fields);
// Nothing when the text would exceed `max_bytes` (the caller removes the stale
// manifest).
std::optional<std::string> format_input_manifest(const Digest& secret,
                                                 const InputManifest& manifest,
                                                 size_t max_bytes);
// The manifest `bytes` hold, or nothing (size, MAC, exact grammar). Never
// throws on content.
std::optional<InputManifest> parse_input_manifest(const Digest& secret,
                                                  std::string_view bytes,
                                                  size_t max_bytes);
// parse_input_manifest of a regular file read with read_bounded(max_bytes);
// nothing on any failure.
std::optional<InputManifest> read_input_manifest(
    const Digest& secret, const std::filesystem::path& file, size_t max_bytes);

}  // namespace crux

#endif  // AGNI_SRC_CACHE_INPUT_MANIFEST_H_
