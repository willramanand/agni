#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/StringHash.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/BodyEffects.hpp"
#include "model/DeferredChecks.hpp"
#include "model/Program.hpp"
#include "model/TypeFacts.hpp"
#include "model/TypeName.hpp"
#include "model/Unit.hpp"
#include "sema/body/InstanceRequest.hpp"
#include "sema/types/NominalLayout.hpp"

namespace Agni
{

struct BodyResult;
struct GenericParam;
struct Structure;
struct Enumeration;
struct Function;
struct Module;
struct Source;

// One draft owns its mutable caches, diagnostics destination and deferred
// requests. Canonical declarations remain with the program through the join.
struct BodyCheckContext
{
    const Program* m_Program = nullptr;
    Unit* m_Unit = nullptr;
    Source* m_TaskSource = nullptr;
    BodyResult* m_Result = nullptr;
    const Function* m_CanonicalFn = nullptr;
    Function* m_DraftFn = nullptr;
    bool m_Speculative = true;

    const Unit* m_CheckingUnit = nullptr;
    const std::vector<GenericParam>* m_TypeParameters = nullptr;
    bool m_OpaquePointee = false;
    size_t m_TypeNesting = 0;
    size_t m_AliasLevel = 0;
    size_t m_AliasTargetsResolving = 0;
    int m_InstanceNesting = 0;
    std::vector<std::string> m_UnsettledInstances;
    std::vector<DeferredStorageCheck> m_DeferredStorage;
    std::vector<DeferredCopyCheck> m_DeferredCopy;
    std::vector<DeferredBoundCheck> m_DeferredBounds;

    size_t m_BaseAliasResultPositions = 0;
    size_t m_DeltaAliasResultPositions = 0;
    size_t m_DeltaRootResultPositions = 0;
    size_t m_DeltaStdResultPositions = 0;

    std::unordered_map<uint64_t, std::pair<TypeName, size_t>> m_LocalResultPositionMemo;
    std::unordered_map<uint64_t, TypeFacts> m_LocalTypeFacts;
    WorkerLayouts m_LayoutCache;

    std::vector<Structure*> m_TouchedNonRootStructs;
    std::vector<Enumeration*> m_TouchedNonRootEnums;
    std::vector<const Module*> m_ImplicitImportUses;
    std::vector<const Module*> m_ConsumedConstModules;
    bool m_HasConstFor = false;
    bool m_ReclaimFailed = false;
    bool m_SnapshotReclaimFailed = false;

    std::optional<DeferredInstanceRequest> m_MissRequest;
    bool m_DeferNonInstance = false;

    bool m_RecordingPlain = false;
    bool m_ReplayingEffects = false;
    bool m_CaptureFailed = false;
    bool m_TraceEffects = false;
    std::string m_CurrentPlainFn;
    uint32_t m_EffectScopeDepth = 0;
    uint64_t m_NonReplayableEffects = 0;
    BodyEffects m_ActiveEffects;
};

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) -- thread-local worker ctx used across sema
inline thread_local BodyCheckContext* g_ActiveBodyCtx = nullptr;

inline auto ActiveWorkerLayouts() -> WorkerLayouts*
{
    return g_ActiveBodyCtx ? &g_ActiveBodyCtx->m_LayoutCache : nullptr;
}

inline auto ActiveCheckingUnit(const Program& program) noexcept -> const Unit*
{
    return g_ActiveBodyCtx ? g_ActiveBodyCtx->m_CheckingUnit : program.m_CheckingUnit;
}

inline auto ActiveTypeParameters(const Program& program) noexcept -> const std::vector<GenericParam>*
{
    return g_ActiveBodyCtx ? g_ActiveBodyCtx->m_TypeParameters : program.m_TypeParameters;
}

// A scope guard pins this slot on entry. Its worker or program must outlive
// the guard, even if another worker becomes active before restoration.
inline auto ActiveTypeParameterSlot(Program& program) noexcept -> const std::vector<GenericParam>*&
{
    return g_ActiveBodyCtx ? g_ActiveBodyCtx->m_TypeParameters : program.m_TypeParameters;
}

inline void SetActiveTypeParameters(Program& program, const std::vector<GenericParam>* params) noexcept
{
    ActiveTypeParameterSlot(program) = params;
}

inline auto ActiveOpaquePointee(Program& program) noexcept -> bool&
{
    return g_ActiveBodyCtx ? g_ActiveBodyCtx->m_OpaquePointee : program.m_OpaquePointee;
}

inline auto ActiveTypeNesting(Program& program) noexcept -> size_t&
{
    return g_ActiveBodyCtx ? g_ActiveBodyCtx->m_TypeNesting : program.m_TypeNesting;
}

inline auto ActiveAliasLevel(Program& program) noexcept -> size_t&
{
    return g_ActiveBodyCtx ? g_ActiveBodyCtx->m_AliasLevel : program.m_AliasLevel;
}

inline auto ActiveAliasTargetsResolving(Program& program) noexcept -> size_t&
{
    return g_ActiveBodyCtx ? g_ActiveBodyCtx->m_AliasTargetsResolving : program.m_AliasTargetsResolving;
}

inline auto ActiveInstanceNesting(Program& program) noexcept -> int&
{
    return g_ActiveBodyCtx ? g_ActiveBodyCtx->m_InstanceNesting : program.m_InstanceNesting;
}

inline auto ActiveUnsettledInstances(Program& program) noexcept -> std::vector<std::string>&
{
    return g_ActiveBodyCtx ? g_ActiveBodyCtx->m_UnsettledInstances : program.m_UnsettledInstances;
}

inline auto ActiveDeferredStorage(Program& program) noexcept -> std::vector<DeferredStorageCheck>&
{
    return g_ActiveBodyCtx ? g_ActiveBodyCtx->m_DeferredStorage : program.m_DeferredStorage;
}

inline auto ActiveDeferredCopy(Program& program) noexcept -> std::vector<DeferredCopyCheck>&
{
    return g_ActiveBodyCtx ? g_ActiveBodyCtx->m_DeferredCopy : program.m_DeferredCopy;
}

inline auto ActiveDeferredBounds(Program& program) noexcept -> std::vector<DeferredBoundCheck>&
{
    return g_ActiveBodyCtx ? g_ActiveBodyCtx->m_DeferredBounds : program.m_DeferredBounds;
}

inline auto ActiveAliasResultPositions(const Program& program) noexcept -> size_t
{
    if (!g_ActiveBodyCtx)
    {
        return program.m_AliasResultPositions;
    }
    const size_t k_Base = g_ActiveBodyCtx->m_BaseAliasResultPositions;
    const size_t k_Delta = g_ActiveBodyCtx->m_DeltaAliasResultPositions;
    return k_Delta > SIZE_MAX - k_Base ? SIZE_MAX : k_Base + k_Delta;
}

inline void DeferNonInstanceTask() noexcept
{
    if (g_ActiveBodyCtx)
    {
        g_ActiveBodyCtx->m_MissRequest.reset();
        g_ActiveBodyCtx->m_DeferNonInstance = true;
    }
    RecordThreadDeferred();
}

inline void DeferInstanceTask(DeferredInstanceRequest req) noexcept
{
    if (g_ActiveBodyCtx)
    {
        g_ActiveBodyCtx->m_MissRequest = std::move(req);
        g_ActiveBodyCtx->m_DeferNonInstance = false;
    }
    RecordThreadDeferred();
}

inline auto ActiveUnitSource(const Unit& u) noexcept -> Source*
{
    if (const auto* ctx = g_ActiveBodyCtx; ctx && ctx->m_Speculative)
    {
        if (ctx->m_Unit == &u && ctx->m_TaskSource)
        {
            return ctx->m_TaskSource;
        }
        DeferNonInstanceTask();
        return nullptr;
    }
    return u.m_Source;
}

// Install only for the lifetime of this task. Exceptions and deferred misses
// must restore the calling thread's previous context, including nested checks.
class ScopedWorkerContext
{
public:
    explicit ScopedWorkerContext(BodyCheckContext& current) noexcept
        : m_Previous(std::exchange(g_ActiveBodyCtx, &current))
    {
    }
    ScopedWorkerContext(const ScopedWorkerContext&) = delete;
    auto operator=(const ScopedWorkerContext&) -> ScopedWorkerContext& = delete;
    ~ScopedWorkerContext()
    {
        g_ActiveBodyCtx = m_Previous;
    }

private:
    BodyCheckContext* m_Previous;
};

} // namespace Agni
