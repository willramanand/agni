#pragma once

namespace Agni
{

struct PassReport;
struct Program;
struct Type;
struct BodyCheckRunStats;
// If supplied, stats are reset before the first phase and reflect this check
// alone even when checking stops before all bodies finish.
void Check(Program& program, bool executable, BodyCheckRunStats* stats = nullptr, const PassReport* report = nullptr);
// Check a standalone dependency for serialization, retaining its entry module's
// obligations.
void CheckPackageForSnapshot(Program& program, const PassReport* report = nullptr);

enum class ThreadMarker
{
    Transfer,
    Share
};
auto HasThreadMarker(const Program& program, const Type& type, ThreadMarker marker) -> bool;

} // namespace Agni
