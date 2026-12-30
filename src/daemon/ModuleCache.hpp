#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "base/FileMetadata.hpp"
#include "model/Module.hpp"
#include "source/ModuleLookup.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

// --- 1. In-memory Module Source & Parsed-AST Cache ---

inline constexpr size_t k_ModuleSourceCacheMaxEntries = 512;
inline constexpr size_t k_ModuleSourceCacheMaxBytes = size_t{256} << 20U; // 256 MiB

struct ModuleSourceLookup
{
    std::optional<FileStatMeta> m_Stat;
    std::string m_SourceText;
    std::vector<uint32_t> m_LineStarts;
};

// Returns true for a matching source. If the file changed inside the two-second
// race window, returns false with fresh bytes in source_text so the caller can
// avoid a second read.
auto DaemonLookupModuleSource(const std::filesystem::path& canonicalPath, size_t sourceLimit, ModuleSourceLookup& out)
    -> bool;

// Returns true for a matching cached source (plus `ast_hit = true` & encoded
// AST payload when present). Inside the 2s racily-clean window, verifies exact
// file bytes before trusting cache.
auto DaemonLookupModuleAst(const std::filesystem::path& canonicalPath, size_t sourceLimit, ModuleAstLookup& out)
    -> bool;

// Validates and decodes an encoded AST blob into a fresh `Module`. Returns
// false safely on any corruption/bound violation without modifying `out` or
// bumping reuse counters.
auto DaemonDecodeModuleAst(const std::filesystem::path& canonicalPath, const std::string& bytes, size_t sourceSize,
                           Module& out) -> bool;

// Cache only validated sources that parsed without diagnostics or warnings.
void DaemonStoreModuleSource(const std::filesystem::path& canonicalPath, const FileStatMeta& stat,
                             const Source& source);

// Caches validated source bytes, line index, skip spans, and bounded serialized
// AST together.
void DaemonStoreModuleAst(const std::filesystem::path& canonicalPath, const FileStatMeta& stat, const Source& source,
                          const std::vector<Span>& skipSpans, const Module& module);

auto DaemonAstReuseCount() noexcept -> uint64_t;
auto DaemonAstMissCount() noexcept -> uint64_t;
auto DaemonAstCorruptFallbackCount() noexcept -> uint64_t;
void DaemonResetAstReuseCount() noexcept;
void DaemonNoteAstSkipMismatch(const std::filesystem::path& canonicalPath);
auto DaemonAstFaultInjectionActive() noexcept -> bool;

} // namespace Agni
