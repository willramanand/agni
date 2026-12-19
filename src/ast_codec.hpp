#pragma once

// L0.4-daemon: Bounded binary AST codec for caching parsed Module syntax trees in the daemon.
//
// Wire layout (all integers little-endian):
//   [0..7]   magic: "CLXA01\0\0"
//   [8..11]  version: uint32_t (ast_codec_version)
//   [12..15] flags: uint32_t (reserved, must be 0)
//   [16..19] payload_bytes: uint32_t (byte count of [string_table][module_payload])
//   [20..51] checksum: 32-byte domain-separated BLAKE3 digest over bytes [0..19] + payload
//   [52..]   payload: varint-compressed string table followed by Module AST
//
// Security & memory-safety invariants:
//   - Payload length, total size, and header checksum are verified BEFORE reading payload bytes.
//   - Hard caps on encoded byte size, total AST node count, string count, per-string length,
//     vector item count, and AST recursion depth are enforced on both encode and decode.
//   - Every vector/string `.reserve()` / `.resize()` bounds the declared count against remaining
//     bytes first so truncated or malicious payloads cannot trigger OOM or UB.

#include "base/digest.h"
#include "hash.hpp"
#include "model/module.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace crux {

inline constexpr char ast_codec_magic[8] = {'C', 'L', 'X', 'A', '0', '1', '\0', '\0'};
inline constexpr uint32_t ast_codec_version = 6;
inline constexpr size_t ast_codec_prefix_bytes = 20;
inline constexpr size_t ast_codec_header_bytes =
    52; // 8 magic + 4 ver + 4 flags + 4 len + 32 BLAKE3

inline constexpr size_t ast_codec_max_bytes = size_t{32} << 20;  // 32 MiB encoded payload
inline constexpr size_t ast_codec_max_nodes = 2000000;           // Expr + Stmt + MatchArm + Type
inline constexpr size_t ast_codec_max_strings = size_t{1} << 20; // 1M interned strings
inline constexpr size_t ast_codec_max_string_bytes = size_t{16} << 20; // 16 MiB per string
inline constexpr size_t ast_codec_max_vec_items = size_t{256} << 10;   // 256K elements per vector
inline constexpr size_t ast_codec_max_depth = 512;

struct EncodedModuleAst {
    std::string bytes;
    uint64_t node_count = 0;
    uint64_t string_count = 0;
};

// Computes the canonical header+payload BLAKE3 checksum for a prefix (20 bytes) and payload.
Digest ast_codec_checksum(std::string_view prefix20, std::string_view payload);

// Encodes a parsed Module into a bounded self-contained binary record.
// Returns std::nullopt if the module violates codec limits or has broken internal node links.
std::optional<EncodedModuleAst> encode_module_ast(const Module& module);

// Validates header/checksum/bounds and decodes `bytes` into a fresh `out` backed by its own
// AstArena. Pass `source_size` to validate source spans (`span.start <= span.end <= source_size`),
// or `SIZE_MAX` to skip upper-bound span checks.
bool decode_module_ast(std::string_view bytes, size_t source_size, Module& out);

// Compares two parsed Modules field-by-field (including pointed-to `embeds` and `condition_blocks`
// nodes) and returns true iff they are structurally identical.
bool parsed_modules_equivalent(const Module& a, const Module& b, std::string* mismatch = nullptr);

} // namespace crux
