#include "lowering/api/emit.h"
#include <cstddef>
#include <string>
#include <utility>
#include "ir/builder.h"
#include "ir/text_sink.h"
#include "lowering/api/lower.h"
#include "lowering/api/options.h"
#include "model/Program.hpp"
#include "target.hpp"

namespace Agni
{
auto llvm_ir(const Program& program, const Partition& partition, size_t cgu, const LoweringOptions& options)
    -> LowerTextOutcome
{
    const auto& target = *program.m_Target;
    lowering::IrTypes types;
    lowering::TextSink sink(types, target.llvm_datalayout, target.llvm_triple);
    auto outcome = lowering::Lower(program, partition, cgu, options, types, sink);
    if (!outcome.ok())
    {
        return LowerTextOutcome{{}, outcome.failure, std::move(outcome.message),
                                std::move(outcome.diagnostic)};
    }
    return LowerTextOutcome{sink.finish(), lowering::LowerFailureKind::None, {}, std::nullopt};
}
} // namespace Agni
