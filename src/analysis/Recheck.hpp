#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "base/FileMetadata.hpp"

namespace Agni
{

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
void ForgetRootChecking(Program& program);
void RecheckRoot(Program& program, bool executable, bool& needsFull, const PassReport* report = nullptr);
// Phase 7A: Generalized any-module plain-body incremental recheck for
// WarmProgramCache.
struct DirtyUnitInput
{
    size_t m_UnitIndex = 0;
    std::string m_SourceText;
    std::optional<FileStatMeta> m_ReadStat;
};
struct UnitBodyRecheckOutcome
{
    bool m_Applied = false;            // dirty units' plain bodies checked & committed
    bool m_SyntaxOrCheckError = false; // compile error merged into units[0]->source; rolled back
    bool m_FallbackFull = false;       // declaration/interface/side-effect change; rolled back
    bool m_FailedInBorrow = false;     // true if syntax_or_check_error came from borrow check
    std::vector<size_t> m_CheckedUnits;
};
auto RecheckNonRootBodies(Program& program, const std::vector<DirtyUnitInput>& dirtyUnits, bool executable,
                          uint64_t& borrowWork, double* resolveMsOut = nullptr, double* borrowMsOut = nullptr,
                          const PassReport* report = nullptr) -> UnitBodyRecheckOutcome;

} // namespace Agni
