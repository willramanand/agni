#include "lowering/api/Emit.hpp"
#include <cstddef>
#include <string>
#include <utility>
#include "ir/Builder.hpp"
#include "ir/TextSink.hpp"
#include "lowering/api/Lower.hpp"
#include "lowering/api/Options.hpp"
#include "model/Program.hpp"
#include "Target.hpp"

namespace Agni
{
auto LlvmIr(const Program& program, const Partition& partition, size_t cgu, const LoweringOptions& options)
    -> LowerTextOutcome
{
    const auto& target = *program.m_Target;
    Lowering::IrTypes types;
    Lowering::TextSink sink(types, target.m_LlvmDatalayout, target.m_LlvmTriple);
    auto outcome = Lowering::Lower(program, partition, cgu, options, types, sink);
    if (!outcome.Ok())
    {
        return LowerTextOutcome{{}, outcome.m_Failure, std::move(outcome.m_Message), std::move(outcome.m_Diagnostic)};
    }
    return LowerTextOutcome{sink.Finish(), Lowering::LowerFailureKind::None, {}, std::nullopt};
}
} // namespace Agni
