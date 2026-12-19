#ifndef AGNI_SRC_MODEL_UNIT_H_
#define AGNI_SRC_MODEL_UNIT_H_

#include <cstddef>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "model/declarations.h"
#include "model/function.h"
#include "model/module.h"
#include "platform/file_stat.h"
#include "source/source_file.h"

namespace crux {

struct Unit {
  Source* source;
  std::unique_ptr<Source> storage;
  Module module;
  std::map<std::string, size_t> imports;
  std::map<std::string, size_t> import_paths;
  // D1105 (W0922): imported modules a method resolved through without the
  // source naming them (an impl / conformance statement found via a module
  // import, D569). Written by the unit's own checker only; the unused-import
  // lint reads it after the check.
  std::vector<const Module*> implicit_import_uses;
  struct ImportedSymbol {
    enum Kind {
      Structure,
      Enumeration,
      Function,
      Constant,
      Alias,
      Interface,
      Static
    } kind;
    size_t unit;  // the defining unit, also through `pub import` re-exports
                  // (R5.3d)
    std::string name;
    Span declaration_span, import_span;
    bool reexported =
        false;  // bound by `pub import`: importers of this unit may name it
  };
  std::map<std::string, ImportedSymbol> imported_symbols;
  std::map<std::string, ImportedSymbol> symbol_paths;
  // Public aliases bind to the role whose declaration lives in the hidden leaf.
  std::map<std::string, LangItem> builtin_types;
  std::string package_id;
  // Loaded from the shipped stdlib/ (D554): only these units reach std-internal
  // primitives such as the unchecked StringView retype (D556).
  bool shipped_std = false;
  // Phase 8A: true when this `shipped_std` unit was hydrated from a verified
  // binary `std.cxmod` snapshot (already target-selected, checked, and
  // borrow-checked).
  bool snapshot_hydrated = false;
  std::vector<Span> inactive_spans;
  // The path runtime panics print: relative to the unit's module root, `/`
  // separators (load_program fills it; empty -> lowering uses source->path).
  std::string runtime_path;
  // Editor loads only (a SourceProvider given): the disk file's (size, write
  // time), equal just before and just after the loader read it, so a write
  // during the read cannot hide behind a later stamp (D241 root recheck base).
  // Unset for open documents, the CLI, or when the two stamps differ.
  struct DiskStamp {
    uintmax_t size = 0;
    std::filesystem::file_time_type time{};
  };
  std::optional<DiskStamp> disk_stamp;
  // Phase 4A: FileStatMeta captured when this unit's bytes were read (for
  // mid-build edit detection before storing into WarmProgramCache).
  std::optional<FileStatMeta> read_stat;
  // L4 (D642): the files this unit's `@build::embed` literals read (canonical
  // path, bytes), in source order. Their bytes join the unit's CGU key and the
  // no-op input manifest.
  struct EmbeddedFile {
    std::string path, bytes;
  };
  std::vector<EmbeddedFile> embedded;
  // Snapshot accounting, written only by the serial checker and worker commit.
  // Package snapshots include just the units they own, never their
  // dependencies.
  mutable size_t package_result_positions = 0;
};
// D1106: `pub(pkg)` scope. The shipped std is one package of its own, apart
// from the package being built (single-file builds give both an empty id).
inline bool same_package(const Unit& a, const Unit& b) {
  return a.shipped_std == b.shipped_std &&
         (a.shipped_std || a.package_id == b.package_id);
}

}  // namespace crux

#endif  // AGNI_SRC_MODEL_UNIT_H_
