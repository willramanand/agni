#pragma once

#include <cstddef>
#include <vector>

#include "diagnostics/Diagnostic.hpp"

namespace Agni
{

struct Program;
struct WorkerOutcome;

// The worker pool merges diagnostics by task key. Recover the segments for
// each completed slot, then remove the merged tails before ordered commit.
// Keep restoration explicit so an exceptional join follows its original path.
class WaveDiagnostics
{
public:
    explicit WaveDiagnostics(Program& program);
    void AssignSlot(size_t unit, const WorkerOutcome& outcome, std::vector<Diagnostic>& diagnostics,
                    std::vector<Diagnostic>& warnings);
    void RestoreSources();

private:
    struct Mark
    {
        size_t m_DiagnosticStart = 0;
        size_t m_WarningStart = 0;
        size_t m_NextDiagnostic = 0;
        size_t m_NextWarning = 0;
    };
    Program& m_Program;
    std::vector<Mark> m_Marks;
};

} // namespace Agni
