#pragma once
// Editor root recheck (history.md#editor-tooling-r3 R3c.2, D241-D244): a document edit re-checks
// only the open document's unit (units[0]) of its previous analysis's program; every unit it
// imports stays loaded and checked. The rules here decide when that equals a full analysis; any
// doubt runs the full analysis instead, with the reason recorded.
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "source/PackagePlan.hpp"
#include "modules/SourceProvider.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "Target.hpp"

#include <filesystem>
#include <string>
#include <vector>

namespace Agni
{
// Where one loaded unit's text came from, for the next edit's reuse check: an open document
// (compared by text then) or a disk file, stamped (size, write time) around the loader's read
// (Unit::disk_stamp).
struct UnitOrigin
{
    std::string m_Path;
    bool m_Stamped = false;
    uintmax_t m_Size = 0;
    std::filesystem::file_time_type m_Time;
};
// Replay a loader observation, including the current editor overlays.
auto EditorProbeAnswer(const InputProbe& probe, const SourceProvider& sources) -> std::string;

// Origins of every unit but units[0] (index i - 1 for units[i]).
auto UnitOrigins(const Program& program, const SourceProvider& sources) -> std::vector<UnitOrigin>;

// Why `program` (a finished analysis) cannot serve as the base of a root recheck, independent of
// the new root text; empty when it can. Its phases must have run to the end over every unit
// once (the caller records that: Program::phases_complete right after the full check, kept
// through an interrupted recheck, which forget_root_checking undoes), no unit but the root may
// hold a diagnostic, every file-system probe the loader made must answer
// the same now (as the loader asks it, open documents included), and every imported unit's text
// must be what the loader would read now. `trust_disk` (D272): the caller knows
// no file changed on disk and the set of open documents is the same since `program`'s disk view
// was last checked; the file-system probes and disk stamps are skipped then (open documents'
// texts are still compared).
auto BaseBlocker(const Program& program, const std::vector<UnitOrigin>& origins, const SourceProvider& sources,
                 bool trustDisk = false) -> std::string;

// Why the new root `module` (parsed and target-selected, the loader's input) cannot replace
// units[0] of `program`; empty when it can: the same module identity under `plan`, the same
// imports in the same order (all the loader decides from the root text), no new declaration
// name an import alias takes, and budgets a full check of the new program would not exceed
// sooner. `root_bytes`: the new root text's size.
auto RootBlocker(const Program& program, const Module& module, const SourcePlan* plan, size_t rootBytes) -> std::string;

// What the loader's constructor does to the entry module after analyze() selected it: the second
// target selection (into the unit's inactive spans) and the package prefix on the module name.
void PrepareRoot(Source& source, Module& module, const SourcePlan* plan, const TargetDescription& target,
                 std::vector<Span>& inactiveSpans);
void PrepareRoot(Source& source, Module& module, const SourcePlan* plan, const struct BuildConfig& build,
                 std::vector<Span>& inactiveSpans);

// Replaces units[0] by the new root (after forget_root_checking): its source, module and
// inactive spans; the import bookkeeping the loader derived from it stays (root_blocker proved
// it equal) with its spans moved to the new text.
void InstallRoot(Program& program, Source& source, Module module, std::vector<Span> inactive);
} // namespace Agni
