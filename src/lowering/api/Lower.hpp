#pragma once

#include <cstddef>
#include <optional>
#include <string>

#include "ir/Builder.hpp"
#include "source/Span.hpp"

namespace Agni
{
struct Program;
struct LoweringOptions;
struct Partition;
struct Source;
} // namespace Agni

namespace Agni::Lowering
{
class IrTypes;
class Sink;

enum class LowerFailureKind
{
    None,
    InternalError,
    SummaryStale,
    Diagnostic
};

struct LowerDiagnostic
{
    const Source* m_Source = nullptr;
    std::string m_Code;
    std::string m_Message;
    Span m_Span{};
};

struct LowerOutcome
{
    IrCounts m_Counts;
    LowerFailureKind m_Failure = LowerFailureKind::None;
    std::string m_Message;
    std::optional<LowerDiagnostic> m_Diagnostic;
    [[nodiscard]]
    auto Ok() const noexcept -> bool
    {
        return m_Failure == LowerFailureKind::None;
    }
    [[nodiscard]]
    auto SummaryStale() const noexcept -> bool
    {
        return m_Failure == LowerFailureKind::SummaryStale;
    }
    [[nodiscard]]
    auto InternalError() const noexcept -> bool
    {
        return m_Failure == LowerFailureKind::InternalError;
    }
    [[nodiscard]]
    auto HasDiagnostic() const noexcept -> bool
    {
        return m_Failure == LowerFailureKind::Diagnostic && m_Diagnostic.has_value();
    }
};

// Lowers CGU `cgu` of `partition` (partition/partition.h) into `sink`
// (crux::llvm_ir passes a TextSink, LowerToLlvm an LlvmSink); `types` (fresh
// per CGU) owns every IR type the sink sees. Returns what was emitted
// (IrCounts) or a sticky failure (internal error / stale summary).
auto Lower(const Program& program, const Partition& partition, size_t cgu, const LoweringOptions& options,
           IrTypes& types, Sink& sink) -> LowerOutcome;
} // namespace Agni::Lowering
