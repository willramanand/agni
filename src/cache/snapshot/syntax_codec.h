#ifndef AGNI_SRC_CACHE_SNAPSHOT_SYNTAX_CODEC_H_
#define AGNI_SRC_CACHE_SNAPSHOT_SYNTAX_CODEC_H_

// The daemon caches parsed modules in a little-endian record.
//
// Bytes 0-7 hold the magic, 8-11 the version and 12-15 zero flags.
// Bytes 16-19 give the length of the payload starting at byte 52.
// Bytes 20-51 hold a domain-separated BLAKE3 checksum over the first
// 20 bytes and the payload. The payload begins with a varint-compressed
// string table followed by the module AST.
//
// Validate the total length, payload length and checksum before decoding.
// Both directions bound node counts, vector and string lengths, depth
// and total bytes. Check declared counts against remaining bytes before
// reserving or resizing storage.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "base/digest.h"
#include "model/module.h"

namespace crux {

inline constexpr char ast_codec_magic[8] = {'C', 'L', 'X',  'A',
                                            '0', '1', '\0', '\0'};
inline constexpr uint32_t ast_codec_version = 6;
inline constexpr size_t ast_codec_prefix_bytes = 20;
inline constexpr size_t ast_codec_header_bytes =
    52;  // 8 magic + 4 ver + 4 flags + 4 len + 32 BLAKE3

inline constexpr size_t ast_codec_max_bytes = size_t{32}
                                              << 20;  // 32 MiB encoded payload
inline constexpr size_t ast_codec_max_nodes =
    2000000;  // Expr + Stmt + MatchArm + Type
inline constexpr size_t ast_codec_max_strings = size_t{1}
                                                << 20;  // 1M interned strings
inline constexpr size_t ast_codec_max_string_bytes =
    size_t{16} << 20;  // 16 MiB per string
inline constexpr size_t ast_codec_max_vec_items =
    size_t{256} << 10;  // 256K elements per vector
inline constexpr size_t ast_codec_max_depth = 512;

struct EncodedModuleAst {
  std::string bytes;
  uint64_t node_count = 0;
  uint64_t string_count = 0;
};

// Computes the canonical header+payload BLAKE3 checksum for a prefix (20 bytes)
// and payload.
Digest ast_codec_checksum(std::string_view prefix20, std::string_view payload);

// Encodes a parsed Module into a bounded self-contained binary record.
// Returns std::nullopt if the module violates codec limits or has broken
// internal node links.
std::optional<EncodedModuleAst> encode_module_ast(const Module& module);

// Validates header/checksum/bounds and decodes `bytes` into a fresh `out`
// backed by its own AstArena. Pass `source_size` to validate source spans
// (`span.start <= span.end <= source_size`), or `SIZE_MAX` to skip upper-bound
// span checks.
bool decode_module_ast(std::string_view bytes, size_t source_size, Module& out);

}  // namespace crux

#endif  // AGNI_SRC_CACHE_SNAPSHOT_SYNTAX_CODEC_H_
