#include "lowering/api/Emit.hpp"
#include <cstddef>
#include <string>
#include <utility>
#include "ir/Builder.hpp"
#include "ir/TextSink.hpp"
#include "lowering/api/Lower.hpp"
#include "lowering/api/Options.hpp"
#include "model/Program.hpp"
#include "target.hpp"

namespace Agni
{
auto llvm_ir(const Program& program, const Partition& partition, size_t cgu, const LoweringOptions& options)
    -> LowerTextOutcome
{
    const auto& target = *program.m_Target;
    Lowering::IrTypes types;
    Lowering::TextSink sink(types, target.llvm_datalayout, target.llvm_triple);
    auto outcome = Lowering::Lower(program, partition, cgu, options, types, sink);
    if (!outcome.ok())
    {
        return LowerTextOutcome{{}, outcome.failure, std::move(outcome.message),
                                std::move(outcome.diagnostic)};
    }
    return LowerTextOutcome{sink.finish(), Lowering::LowerFailureKind::None, {}, std::nullopt};
}
} // namespace Agni
