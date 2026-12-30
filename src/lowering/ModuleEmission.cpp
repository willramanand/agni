#include "lowering/api/Lower.hpp"
#include <cstddef>
#include <string>
#include <utility>
#include "ir/Builder.hpp"
#include "ir/Sink.hpp"
#include "lowering/api/Options.hpp"
#include "lowering/Backend.hpp"
#include "lowering/SafeOptConfig.hpp"
#include "model/Program.hpp"
#include "partition/Partition.hpp"
#include "Target.hpp"

namespace Agni::Lowering
{
namespace
{
void DeclareRuntime(ModuleBuilder& module, const IrTypes& types, bool optAttrs)
{
    // The runtime (runtime/panic.c); emission prints these declarations.
    const auto k_Pointer = types.Ptr();
    const auto k_I32 = types.I32();
    const auto k_Void = types.VoidType();
    module.Declare({"agni_panic", k_Void, {k_Pointer, k_Pointer, k_I32, k_I32}, {}, {}});
    Callee allocate{"agni_allocate", k_Pointer, {types.I64(), types.I64(), k_Pointer, k_Pointer, k_I32, k_I32}, {}, {}};
    if (optAttrs)
    {
        allocate.m_ResultAttributes = {{Attribute::NoAlias, Attribute::NonNull, Attribute::NoUndef}};
    }
    module.Declare(allocate);
    module.Declare({"agni_deallocate", k_Void, {k_Pointer, types.I64(), types.I64(), k_Pointer}, {}, {}});
    module.Declare({"agni_note_drop", k_Void, {k_Pointer}, {}, {}});
}
} // namespace

Backend::Backend(const Program& program, const Partition& partition, size_t cgu, const LoweringOptions& options,
                 IrTypes& types, Sink& sink)
    : m_Program(program), m_Partition(partition), m_Cgu(partition.m_Cgus.at(cgu)), m_Options(options), m_Types(types),
      m_Sink(sink), m_MemoryNames(partition.m_MemoryNames)
{
    m_SafeOpt = ResolveSafeOptConfig(options);
    if (options.m_AddressSanitizer)
    {
        // H1.5 (D81): the `asan` pass instruments only functions with `sanitize_address`.
        m_Module.m_EveryFunction.m_Kinds.push_back(Attribute::SanitizeAddress);
    }
    if (options.m_ThreadSanitizer)
    {
        // R8.2: the `tsan` pass instruments only functions with `sanitize_thread`.
        m_Module.m_EveryFunction.m_Kinds.push_back(Attribute::SanitizeThread);
    }
    // H5.2: a non-default CPU / feature set marks every function (clang's shape), so the
    // per-function slot H7.4 reuses exists; the default configuration adds nothing.
    if (auto features = LlvmTargetFeatures(program.m_Build); !features.empty())
    {
        m_Module.m_EveryFunction.m_Strings.emplace_back("target-cpu", LlvmTargetCpu(program.m_Build));
        m_Module.m_EveryFunction.m_Strings.emplace_back("target-features", std::move(features));
    }
    // A call into another CGU declares the callee from its signature (fast-builds-p1c 12a).
    m_Module.m_Resolve = [this](const std::string& name)
    {
        return ResolveCallee(name, false, 0);
    };
    DeclareRuntime(m_Module, types, m_SafeOpt.m_Attrs);
    // Publish the borrowed callback last. If construction fails earlier,
    // the caller's type table must not retain a pointer to this object.
    types.m_OnNamed = [this](class IrType named)
    {
        DefineNamed(named);
    };
}

Backend::~Backend()
{
    m_Types.m_OnNamed = nullptr;
}

auto Backend::Emit() && -> LowerOutcome
{
    EmitDefinitions();
    if (SummaryStale())
    {
        return LowerOutcome{{}, LowerFailureKind::SummaryStale, {}, std::nullopt};
    }
    if (m_FailureKind == LowerFailureKind::Diagnostic)
    {
        return LowerOutcome{
            {}, LowerFailureKind::Diagnostic, std::move(m_FailureMessage), std::move(m_FailureDiagnostic)};
    }
    if (m_FailureKind == LowerFailureKind::InternalError)
    {
        return LowerOutcome{{}, LowerFailureKind::InternalError, std::move(m_FailureMessage), std::nullopt};
    }
    if (m_Types.HasError())
    {
        return LowerOutcome{{}, LowerFailureKind::InternalError, std::string(m_Types.Error()), std::nullopt};
    }
    auto counts = m_Module.Counts();
    counts.m_CrossUnitCallees = TakeCrossUnitCallees();
    return LowerOutcome{std::move(counts), LowerFailureKind::None, {}, std::nullopt};
}

auto Lower(const Program& program, const Partition& partition, size_t cgu, const LoweringOptions& options,
           IrTypes& types, Sink& sink) -> LowerOutcome
{
    return Backend(program, partition, cgu, options, types, sink).Emit();
}
} // namespace Agni::Lowering
