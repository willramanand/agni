#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "model/BodyChecks.hpp"
#include "model/BodyEffects.hpp"
#include "model/Function.hpp"
#include "model/Type.hpp"
#include "sema/body/InstanceRequest.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct Unit;
struct Program;
struct Source;
struct Module;
struct Structure;
struct Enumeration;
struct InstanceCall;
struct GenericParam;

struct ConcreteGenericCall
{
    const Function* m_Fn = nullptr;
    std::vector<Type> m_Args;
    Unit* m_Unit = nullptr;
    Span m_CallSpan;
};
struct VoidCallback
{
    size_t m_Slot = 0;
    Span m_Use;
    const GenericParam* m_Bound = nullptr;
};
struct VoidCall
{
    std::shared_ptr<const InstanceCall> m_Call;
    Span m_Use;
    std::vector<VoidCallback> m_Callbacks;
    const Source* m_Declaration;

    [[nodiscard]]
    auto CallbackFor(size_t slot) const -> const VoidCallback*
    {
        const VoidCallback* match = nullptr;
        for (const auto& callback : m_Callbacks)
        {
            if (callback.m_Slot == slot)
            {
                if (match)
                {
                    return nullptr; // Several callbacks share this result slot.
                }
                match = &callback;
            }
        }
        return match;
    }
};

// Each task owns a draft and the side effects to adopt if it commits.
// Declaration pointers refer to the canonical program across worker joins.
struct WorkerOutcome
{
    bool m_Skipped = false;
    bool m_Deferred = false;
    bool m_DeferNonInstance = false;
    bool m_Checked = false;
    bool m_Stopped = false;
    bool m_Plain = false;
    bool m_CaptureFailed = false;
    uint64_t m_NonReplayableEffects = 0;
    BodyEffects m_ActiveEffects;
    std::optional<DeferredInstanceRequest> m_MissRequest;
    std::unique_ptr<Function> m_Draft;
    std::vector<ProgramConstForReq> m_ConstForReqs;
    std::vector<ProgramStaticAssertReq> m_StaticAssertReqs;
    std::vector<ConcreteGenericCall> m_ConcreteCalls;
    std::vector<ProgramGenericCallEdge> m_GenericEdges;
    std::vector<VoidCall> m_VoidCallsOut;
    std::vector<std::pair<const Function*, std::string>> m_SelfHits;
    std::vector<Structure*> m_TouchedNonRootStructs;
    std::vector<Enumeration*> m_TouchedNonRootEnums;
    std::vector<const Module*> m_ImplicitImportUses;
    std::vector<const Module*> m_ConsumedConstModules;
    size_t m_DeltaAliasResultPositions = 0;
    size_t m_DeltaRootResultPositions = 0;
    size_t m_DeltaStdResultPositions = 0;
    bool m_HasConstFor = false;
    bool m_ReclaimFailed = false;
    bool m_SnapshotReclaimFailed = false;
    size_t m_DiagCount = 0;
    size_t m_WarnCount = 0;
};

// Clone the body onto the heap even when a unit arena is active. Commit
// transfers only checked fields and moves local IDs into the serial range.
auto CloneFunctionForBody(const Function& f) -> std::unique_ptr<Function>;
void CommitFunctionDraft(Function& orig, Function& draft, int32_t oldBase, int32_t nextLocalSymbol, int& nextId);
void ApplyWorkerState(Program& program, Unit& unit, const WorkerOutcome& out);

} // namespace Agni
