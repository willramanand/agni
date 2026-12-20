#ifndef AGNI_SRC_DAEMON_MODULE_CACHE_H_
#define AGNI_SRC_DAEMON_MODULE_CACHE_H_

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "model/module.h"
#include "platform/file_stat.h"
#include "source/source_file.h"
#include "source/span.h"

namespace crux {

// --- 1. In-memory Module Source & Parsed-AST Cache ---

inline constexpr size_t module_source_cache_max_entries = 512;
inline constexpr size_t module_source_cache_max_bytes = size_t{256}
                                                        << 20;  // 256 MiB

struct ModuleSourceLookup {
  std::optional<FileStatMeta> stat;
  std::string source_text;
  std::vector<uint32_t> line_starts;
};

struct ModuleAstLookup {
  bool source_hit = false;
  bool ast_hit = false;
  std::optional<FileStatMeta> stat;
  std::string source_text;
  std::vector<uint32_t> line_starts;
  std::vector<Span> skip_spans;
  std::shared_ptr<const std::string> ast_bytes;
};

// Returns true for a matching source. If the file changed inside the two-second
// race window, returns false with fresh bytes in source_text so the caller can
// avoid a second read.
bool daemon_lookup_module_source(const std::filesystem::path& canonical_path,
                                 size_t source_limit, ModuleSourceLookup& out);

// Returns true for a matching cached source (plus `ast_hit = true` & encoded
// AST payload when present). Inside the 2s racily-clean window, verifies exact
// file bytes before trusting cache.
bool daemon_lookup_module_ast(const std::filesystem::path& canonical_path,
                              size_t source_limit, ModuleAstLookup& out);

// Validates and decodes an encoded AST blob into a fresh `Module`. Returns
// false safely on any corruption/bound violation without modifying `out` or
// bumping reuse counters.
bool daemon_decode_module_ast(const std::filesystem::path& canonical_path,
                              const std::string& bytes, size_t source_size,
                              Module& out);

// Cache only validated sources that parsed without diagnostics or warnings.
void daemon_store_module_source(const std::filesystem::path& canonical_path,
                                const FileStatMeta& stat, const Source& source);

// Caches validated source bytes, line index, skip spans, and bounded serialized
// AST together.
void daemon_store_module_ast(const std::filesystem::path& canonical_path,
                             const FileStatMeta& stat, const Source& source,
                             const std::vector<Span>& skip_spans,
                             const Module& module);

uint64_t daemon_ast_reuse_count() noexcept;
uint64_t daemon_ast_miss_count() noexcept;
uint64_t daemon_ast_corrupt_fallback_count() noexcept;
void daemon_reset_ast_reuse_count() noexcept;
void daemon_note_ast_skip_mismatch(const std::filesystem::path& canonical_path);
bool daemon_ast_fault_injection_active() noexcept;

}  // namespace crux

#endif  // AGNI_SRC_DAEMON_MODULE_CACHE_H_
