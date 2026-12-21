#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/Digest.hpp"
#include "source/InputProbe.hpp"

namespace Agni
{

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
struct InputFile
{
    std::string m_Path;
    uint64_t m_Size = 0;
    Digest m_Digest{}; // product_digest of the bytes read
    auto operator==(const InputFile&) const -> bool = default;
};
struct InputManifest
{
    Digest m_Context{};     // input_context: toolchain, environment, options, source plan
    std::string m_Output;   // the executable the build wrote
    Digest m_CguManifest{}; // product_digest of the slot's CGU manifest bytes
    uint64_t m_CguCount = 0;
    Digest m_Executable{};            // product_digest of the executable
    std::vector<InputFile> m_Files;   // every source read, the entry first
    std::vector<InputProbe> m_Probes; // in the order the frontend made them
    auto operator==(const InputManifest&) const -> bool = default;
};
// D64: the input manifest read / write bound: the metadata limit (256 MiB; the
// test-only AGNI_INTERNAL_METADATA_LIMIT lowers it). A manifest grows with the
// program (one line per source and probe, ~3 probes per import), so a fixed
// small bound would end no-op builds for large programs; memory stays
// proportional to the file actually read (read_bounded), and the MAC is checked
// before any parsing. A program whose manifest would exceed it writes none.
auto InputManifestSizeBound() -> size_t;
// Keyed digest of the build context fields (length-prefixed,
// "crux-input-context-1").
auto InputContext(const Digest& secret, const std::vector<std::string>& fields) -> Digest;
// Nothing when the text would exceed `max_bytes` (the caller removes the stale
// manifest).
auto FormatInputManifest(const Digest& secret, const InputManifest& manifest, size_t maxBytes)
    -> std::optional<std::string>;
// The manifest `bytes` hold, or nothing (size, MAC, exact grammar). Never
// throws on content.
auto ParseInputManifest(const Digest& secret, std::string_view bytes, size_t maxBytes) -> std::optional<InputManifest>;
// parse_input_manifest of a regular file read with read_bounded(max_bytes);
// nothing on any failure.
auto ReadInputManifest(const Digest& secret, const std::filesystem::path& file, size_t maxBytes)
    -> std::optional<InputManifest>;

} // namespace Agni
