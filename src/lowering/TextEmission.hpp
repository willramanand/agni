#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "lowering/api/Lower.hpp"
#include "lowering/api/Options.hpp"

namespace Agni
{
struct Program;
struct Partition;

namespace Lowering
{
struct MirSourceBlock
{
    std::string m_File;
    std::size_t m_Line = 0;
    std::size_t m_Col = 0;
    std::string m_Symbol;
    std::string m_Text;
};

struct MirEmitOutcome
{
    std::string m_Text;
    std::vector<MirSourceBlock> m_Blocks;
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

// Lowers CGU `cgu` of `partition` to Agni's textual pre-LLVM IR (MIR) and
// records exact source (file, line, col, symbol) spans for every emitted
// instruction and block directly from lowering's AST/IR spans.
auto EmitMirWithSourceMap(const Program& program, const Partition& partition, std::size_t cgu,
                          const LoweringOptions& options = {}) -> MirEmitOutcome;
} // namespace Lowering
} // namespace Agni
