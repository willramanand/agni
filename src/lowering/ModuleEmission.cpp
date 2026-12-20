#include "lowering/api/Lower.hpp"
#include <cstddef>
#include <string>
#include <utility>
#include "ir/Builder.hpp"
#include "ir/Sink.hpp"
#include "lowering/api/Options.hpp"
#include "lowering/Backend.hpp"
#include "model/Program.hpp"
#include "partition/Partition.hpp"
#include "target.hpp"

namespace Agni::Lowering
{
namespace
{
void DeclareRuntime(ModuleBuilder& module, IrTypes& types)
{
    // The runtime (runtime/panic.c); emission prints these declarations.
    const auto k_Pointer = types.ptr();
    const auto k_I32 = types.i32();
    const auto k_Void = types.void_type();
    module.declare({"crux_panic", k_Void, {k_Pointer, k_Pointer, k_I32, k_I32}, {}, {}});
    module.declare(
        {"crux_allocate", k_Pointer, {types.i64(), types.i64(), k_Pointer, k_Pointer, k_I32, k_I32}, {}, {}});
    module.declare({"crux_deallocate", k_Void, {k_Pointer, types.i64(), types.i64(), k_Pointer}, {}, {}});
    module.declare({"crux_note_drop", k_Void, {k_Pointer}, {}, {}});
}
} // namespace

Backend::Backend(const Program& program, const Partition& partition, size_t cgu, const LoweringOptions& options,
                 IrTypes& types, Sink& sink)
    : program(program), partition(partition), cgu(partition.cgus.at(cgu)), options(options), types(types), sink(sink),
      memory_names(partition.memory_names)
{
    if (options.address_sanitizer)
    {
        // H1.5 (D81): the `asan` pass instruments only functions with `sanitize_address`.
        module.every_function.kinds.push_back(Attribute::SanitizeAddress);
    }
    if (options.thread_sanitizer)
    {
        // R8.2: the `tsan` pass instruments only functions with `sanitize_thread`.
        module.every_function.kinds.push_back(Attribute::SanitizeThread);
    }
    // H5.2: a non-default CPU / feature set marks every function (clang's shape), so the
    // per-function slot H7.4 reuses exists; the default configuration adds nothing.
    if (auto features = llvm_target_features(program.m_Build); !features.empty())
    {
        module.every_function.strings.emplace_back("target-cpu", llvm_target_cpu(program.m_Build));
        module.every_function.strings.emplace_back("target-features", std::move(features));
    }
    // A call into another CGU declares the callee from its signature (fast-builds-p1c 12a).
    module.resolve = [this](const std::string& name)
    {
        return ResolveCallee(name, false, 0);
    };
    DeclareRuntime(module, types);
    // Publish the borrowed callback last. If construction fails earlier,
    // the caller's type table must not retain a pointer to this object.
    types.on_named = [this](IrType named)
    {
        define_named(named);
    };
}

Backend::~Backend()
{
    types.on_named = nullptr;
}

auto Backend::Emit() && -> LowerOutcome
{
    EmitDefinitions();
    if (summary_stale())
    {
        return LowerOutcome{{}, LowerFailureKind::SummaryStale, {}, std::nullopt};
    }
    if (failure_kind_ == LowerFailureKind::Diagnostic)
    {
        return LowerOutcome{{}, LowerFailureKind::Diagnostic, std::move(failure_message_),
                            std::move(failure_diagnostic_)};
    }
    if (failure_kind_ == LowerFailureKind::InternalError)
    {
        return LowerOutcome{{}, LowerFailureKind::InternalError, std::move(failure_message_), std::nullopt};
    }
    if (types.has_error())
    {
        return LowerOutcome{{}, LowerFailureKind::InternalError, std::string(types.error()), std::nullopt};
    }
    auto counts = module.counts();
    counts.cross_unit_callees = TakeCrossUnitCallees();
    return LowerOutcome{std::move(counts), LowerFailureKind::None, {}, std::nullopt};
}

auto Lower(const Program& program, const Partition& partition, size_t cgu, const LoweringOptions& options,
           IrTypes& types, Sink& sink) -> LowerOutcome
{
    return Backend(program, partition, cgu, options, types, sink).Emit();
}
} // namespace Agni::Lowering
