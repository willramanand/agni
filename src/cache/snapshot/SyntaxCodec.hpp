#pragma once

// The daemon caches parsed modules in a little-endian record.
//
// Bytes 0-7 hold the magic, 8-11 the version and 12-15 flags
// (bit 0: 0 = Legacy, 1 = Beta2026; bits 1-31 must be zero).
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

#include "base/Digest.hpp"
#include "model/Module.hpp"

namespace Agni
{

inline constexpr char k_AstCodecMagic[8] = {'A', 'G', 'N', 'A', '0', '1', '\0', '\0'};
inline constexpr uint32_t k_AstCodecVersion = 7;
inline constexpr uint32_t k_AstCodecFlagBeta2026 = 1u << 0u;
inline constexpr uint32_t k_AstCodecKnownFlags = k_AstCodecFlagBeta2026;
inline constexpr size_t k_AstCodecPrefixBytes = 20;
inline constexpr size_t k_AstCodecHeaderBytes = 52; // 8 magic + 4 ver + 4 flags + 4 len + 32 BLAKE3

inline constexpr size_t k_AstCodecMaxBytes = size_t{32} << 20u;       // 32 MiB encoded payload
inline constexpr size_t k_AstCodecMaxNodes = 2000000;                 // Expr + Stmt + MatchArm + Type
inline constexpr size_t k_AstCodecMaxStrings = size_t{1} << 20u;      // 1M interned strings
inline constexpr size_t k_AstCodecMaxStringBytes = size_t{16} << 20u; // 16 MiB per string
inline constexpr size_t k_AstCodecMaxVecItems = size_t{256} << 10u;   // 256K elements per vector
inline constexpr size_t k_AstCodecMaxDepth = 512;

struct EncodedModuleAst
{
    std::string m_Bytes;
    uint64_t m_NodeCount = 0;
    uint64_t m_StringCount = 0;
};

// Computes the canonical header+payload BLAKE3 checksum for a prefix (20 bytes)
// and payload.
auto AstCodecChecksum(std::string_view prefix20, std::string_view payload) -> Digest;

// Encodes a parsed Module into a bounded self-contained binary record.
// Returns std::nullopt if the module violates codec limits or has broken
// internal node links.
auto EncodeModuleAst(const Module& module) -> std::optional<EncodedModuleAst>;

// Validates header/checksum/bounds and decodes `bytes` into a fresh `out`
// backed by its own AstArena. Pass `source_size` to validate source spans
// (`span.start <= span.end <= source_size`), or `SIZE_MAX` to skip upper-bound
// span checks.
auto DecodeModuleAst(std::string_view bytes, size_t sourceSize, Module& out) -> bool;

} // namespace Agni
