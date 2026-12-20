#include "lowering/api/emit.h"
#include <cstddef>
#include <string>
#include "ir/builder.h"
#include "ir/text_sink.h"
#include "lowering/api/lower.h"
#include "lowering/api/options.h"
#include "model/program.h"
#include "target.hpp"

namespace crux
{
auto llvm_ir(const Program& program, const Partition& partition, size_t cgu, const LoweringOptions& options)
    -> std::string
{
    const auto& target = *program.target;
    lowering::IrTypes types;
    lowering::TextSink sink(types, target.llvm_datalayout, target.llvm_triple);
    lowering::Lower(program, partition, cgu, options, types, sink);
    return sink.finish();
}
} // namespace crux
