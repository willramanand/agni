#pragma once

#include <cstddef>
#include <vector>

namespace Agni
{

struct Program;
struct Unit;
struct DeferredInstanceRequest;

// Serial phase between worker waves. Take fresh marks for every request,
// reusing the same storage across all rounds in this batch.
class InstanceMaterializer
{
public:
    explicit InstanceMaterializer(Program& program);
    // Called under the requesting unit's arena. A failed or diagnostic-producing
    // request is retried in the ordinary body pass at its original position.
    auto Try(Unit& unit, const DeferredInstanceRequest& request) -> bool;

private:
    Program& m_Program;
    std::vector<size_t> m_DiagnosticMarks;
    std::vector<size_t> m_WarningMarks;
};

} // namespace Agni
