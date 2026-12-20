#ifndef AGNI_SRC_ANALYSIS_RECHECK_H_
#define AGNI_SRC_ANALYSIS_RECHECK_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "base/FileMetadata.hpp"

namespace Agni {

struct PassReport;
struct Program;
// Editor root recheck (D241). forget_root_checking drops what checking
// units[0] added to the program's shared state (its nominal types, the result
// shapes only it resolved, its result budget share, the memos) and never reads
// units[0]->source; it can run again after an interrupted recheck. Then the
// caller installs the new root text and module, and recheck_root runs every
// check phase over units[0] only, every other unit staying as checked. Valid
// only while every other unit checked clean and is unchanged (the caller's
// rules, analysis_session.hpp). Same diagnostics contract as check();
// `needs_full` is set when the result may differ from a full check's (a
// reclaimed shape, D242).
void forget_root_checking(Program& program);
void recheck_root(Program& program, bool executable, bool& needs_full,
                  const PassReport* report = nullptr);
// Phase 7A: Generalized any-module plain-body incremental recheck for
// WarmProgramCache.
struct DirtyUnitInput {
  size_t unit_index = 0;
  std::string source_text;
  std::optional<FileStatMeta> read_stat;
};
struct UnitBodyRecheckOutcome {
  bool applied = false;  // dirty units' plain bodies checked & committed
  bool syntax_or_check_error =
      false;  // compile error merged into units[0]->source; rolled back
  bool fallback_full =
      false;  // declaration/interface/side-effect change; rolled back
  bool failed_in_borrow =
      false;  // true if syntax_or_check_error came from borrow check
  std::vector<size_t> checked_units;
};
UnitBodyRecheckOutcome recheck_non_root_bodies(
    Program& program, const std::vector<DirtyUnitInput>& dirty_units,
    bool executable, uint64_t& borrow_work, double* resolve_ms_out = nullptr,
    double* borrow_ms_out = nullptr, const PassReport* report = nullptr);

}  // namespace Agni

#endif  // AGNI_SRC_ANALYSIS_RECHECK_H_
