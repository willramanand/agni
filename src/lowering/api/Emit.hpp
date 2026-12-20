#pragma once

#include <cstddef>
#include <optional>
#include <string>

#include "lowering/api/Lower.hpp"
#include "lowering/api/Options.hpp"

namespace Agni
{

struct Program;
struct Partition;

struct LowerTextOutcome
{
    std::string m_Text;
    Lowering::LowerFailureKind m_Failure = Lowering::LowerFailureKind::None;
    std::string m_Message;
    std::optional<Lowering::LowerDiagnostic> m_Diagnostic;
    [[nodiscard]]
    auto Ok() const noexcept -> bool
    {
        return m_Failure == Lowering::LowerFailureKind::None;
    }
    [[nodiscard]]
    auto SummaryStale() const noexcept -> bool
    {
        return m_Failure == Lowering::LowerFailureKind::SummaryStale;
    }
    [[nodiscard]]
    auto InternalError() const noexcept -> bool
    {
        return m_Failure == Lowering::LowerFailureKind::InternalError;
    }
    [[nodiscard]]
    auto HasDiagnostic() const noexcept -> bool
    {
        return m_Failure == Lowering::LowerFailureKind::Diagnostic && m_Diagnostic.has_value();
    }
};

// The textual IR of CGU `cgu` of `partition` (partition/partition.h): what
// --emit-llvm writes as `ir/<cgu>.ll` and the sink check compares with the
// module LLVM built.
auto LlvmIr(const Program& program, const Partition& partition, size_t cgu, const LoweringOptions& options = {})
    -> LowerTextOutcome;

} // namespace Agni
