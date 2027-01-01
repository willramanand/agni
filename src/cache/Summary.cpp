#include "cache/Summary.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <expected>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/CguKeys.hpp"
#include "cache/DigestBytes.hpp"
#include "cache/SummaryLimits.hpp"
#include "cache/SurfaceDependencies.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/BodyEffects.hpp"
#include "model/BodySummaries.hpp"
#include "model/BodySummary.hpp"
#include "model/Function.hpp"
#include "model/LanguageMode.hpp"
#include "model/Interface.hpp"
#include "model/Program.hpp"
#include "model/SummaryStale.hpp"
#include "model/SurfaceHash.hpp"
#include "model/Unit.hpp"
#include "partition/CrossUnit.hpp"
#include "partition/Partition.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{
using CacheInternal::DigestBytes;

auto SurfaceDepsSatisfied(const UnitSummary& importer,
                          const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>& upstreamStates)
    -> bool
{
    for (const auto& dep : importer.m_SurfaceDeps)
    {
        const auto k_It = upstreamStates.find(DigestBytes(dep.m_UnitKey));
        if (k_It == upstreamStates.end())
        {
            return false;
        }
        if (!SurfaceDependencyMatches(dep, k_It->second.first, k_It->second.second))
        {
            return false;
        }
    }
    return true;
}

auto ComputeImporterSummaryKey(const Digest& secret, std::string_view context, const Source& importerSource,
                               const std::vector<SurfaceDependency>& deps) -> Digest
{
    Hasher hasher(secret);
    hasher.Update("agni-summary-importer-key-1\n");
    hasher.Update(std::to_string(context.size()) + '\n').Update(context);
    const Digest k_SrcKey = SummarySourceKey(secret, context, importerSource);
    hasher.Update(k_SrcKey.data(), k_SrcKey.size());
    const Digest k_DepKey = CombineConsumedSurfaceKey(secret, deps);
    hasher.Update(k_DepKey.data(), k_DepKey.size());
    return hasher.GetDigest();
}

auto SummarySourceKey(const Digest& secret, std::string_view context, const Source& source) -> Digest
{
    Hasher hasher(secret);
    hasher.Update("agni-summary-source-1\n");
    hasher.Update(std::to_string(context.size()) + "\n").Update(context);
    hasher.Update(std::to_string(source.m_Path.size()) + "\n").Update(source.m_Path);
    hasher.Update(std::to_string(source.m_Text.size()) + "\n").Update(source.m_Text);
    return hasher.GetDigest();
}

void BodySummaries::Index()
{
    m_ByPredict.clear();
    m_BySource.clear();
    m_StdByPredict.clear();
    m_StdBySource.clear();
    if (!m_Read)
    {
        return;
    }
    for (const auto& unit : m_Loaded.m_Units)
    {
        m_ByPredict.emplace(DigestBytes(unit.m_Predict), &unit);
        m_BySource.emplace(DigestBytes(unit.m_Source), &unit);
    }
    for (const auto& unit : m_StdLoaded.m_Units)
    {
        m_StdByPredict.emplace(DigestBytes(unit.m_Predict), &unit);
        m_StdBySource.emplace(DigestBytes(unit.m_Source), &unit);
    }
}

namespace
{
auto UnitSelfCtxKey(const Digest& secret, const Unit& unit) -> Digest
{
    Hasher hasher(secret);
    hasher.Update("agni-sdep-self-key-1\n");
    const std::string& p = unit.m_Source ? unit.m_Source->m_Path : std::string{};
    hasher.Update(std::to_string(p.size()) + '\n').Update(p);
    return hasher.GetDigest();
}

auto UnitSelfInputsVal(const Program& program, size_t index) -> Digest
{
    const auto& unit = *program.m_Units[index];
    Hasher hasher;
    hasher.Update("agni-sdep-self-val-1\n");
    const auto k_Put = [&](std::string_view sv)
    {
        hasher.Update(std::to_string(sv.size()) + '\n').Update(sv);
    };
    k_Put(unit.m_Source ? unit.m_Source->m_Path : std::string_view{});
    k_Put(unit.m_PackageId);
    k_Put(unit.m_RuntimePath);
    k_Put(unit.m_Module.m_Name);
    hasher.Update(std::to_string(unit.m_Embedded.size()) + '\n');
    for (const auto& f : unit.m_Embedded)
    {
        k_Put(f.m_Path);
        const Digest k_D = HashBytes(f.m_Bytes);
        hasher.Update(k_D.data(), k_D.size());
    }
    hasher.Update(std::to_string(unit.m_Module.m_ConditionInputs.size()) + '\n');
    for (const auto& cond : unit.m_Module.m_ConditionInputs)
    {
        k_Put(cond);
    }
    const auto k_IdentitiesRes = ImportedSymbolIdentities(program, index, false);
    if (!k_IdentitiesRes)
    {
        std::fprintf(stderr, "internal error: %s\n", k_IdentitiesRes.error().c_str());
        std::fflush(stderr);
        std::abort();
    }
    k_Put(*k_IdentitiesRes);
    return hasher.GetDigest();
}

auto ReceiverViewsEqualEntries(const ReceiverView& a, const ReceiverView& b) -> bool
{
    if (a.m_Active != b.m_Active || a.m_Entries.size() != b.m_Entries.size())
    {
        return false;
    }
    for (size_t i = 0; i < a.m_Entries.size(); ++i)
    {
        if (a.m_Entries[i].m_Exclusive != b.m_Entries[i].m_Exclusive ||
            a.m_Entries[i].m_FieldIndices != b.m_Entries[i].m_FieldIndices)
        {
            return false;
        }
    }
    return true;
}

auto CollectUnitInferredViews(const Unit& unit) -> std::vector<SummaryReceiverView>
{
    std::vector<SummaryReceiverView> out;
    for (size_t i = 0; i < unit.m_Module.m_Functions.size(); ++i)
    {
        const auto& f = unit.m_Module.m_Functions[i];
        if (f.m_InferredReceiverView.m_Active && !f.m_LinkName.empty())
        {
            out.push_back({static_cast<uint32_t>(i), false, f.m_LinkName, f.m_InferredReceiverView});
        }
    }
    for (size_t i = 0; i < unit.m_Module.m_SynthesizedMethods.size(); ++i)
    {
        const auto& fp = unit.m_Module.m_SynthesizedMethods[i];
        if (fp && fp->m_InferredReceiverView.m_Active && !fp->m_LinkName.empty())
        {
            out.push_back({static_cast<uint32_t>(i), true, fp->m_LinkName, fp->m_InferredReceiverView});
        }
    }
    return out;
}

void RefreshUnitSurfaceState(BodySummaries& summaries, const Program& program, size_t u)
{
    if (u >= program.m_Units.size() || !program.m_Units[u])
    {
        return;
    }
    const Digest k_Skey = UnitSurfaceKey(program, u);
    const std::string k_RawSkey = DigestBytes(k_Skey);
    summaries.m_UnitBySkey[k_RawSkey] = u;
    const auto k_SplitRes = UnitSplitSurfaceHash(program, u);
    if (!k_SplitRes)
    {
        std::fprintf(stderr, "internal error: %s\n", k_SplitRes.error().c_str());
        std::fflush(stderr);
        std::abort();
    }
    summaries.m_CurrentSurfaceStates[k_RawSkey] = {*k_SplitRes, UnitHasReplaceBit(program, u)};
    const Digest k_SelfKey = UnitSelfCtxKey(summaries.m_Secret, *program.m_Units[u]);
    const Digest k_SelfVal = UnitSelfInputsVal(program, u);
    summaries.m_CurrentSurfaceStates[DigestBytes(k_SelfKey)] = {SplitSurfaceHash{k_SelfVal, {}, {}, {}}, false};
}

auto StmtReferencesClosure(const Stmt& st, const std::unordered_set<std::string_view>& closures) -> bool;

auto ExprReferencesClosure(const Expr& e, const std::unordered_set<std::string_view>& closures) -> bool
{
    if (!e.m_Text.empty() && closures.contains(e.m_Text))
    {
        return true;
    }
    for (const auto& arg : e.m_Args)
    {
        if (arg && ExprReferencesClosure(*arg, closures))
        {
            return true;
        }
    }
    if (e.m_Count && ExprReferencesClosure(*e.m_Count, closures))
    {
        return true;
    }
    if (e.m_UpdateBase && ExprReferencesClosure(*e.m_UpdateBase, closures))
    {
        return true;
    }
    for (const auto& arm : e.m_Arms)
    {
        if (!arm)
        {
            continue;
        }
        if ((arm->m_Guard && ExprReferencesClosure(*arm->m_Guard, closures)) ||
            (arm->m_Expr && ExprReferencesClosure(*arm->m_Expr, closures)) ||
            (arm->m_Body && StmtReferencesClosure(*arm->m_Body, closures)))
        {
            return true;
        }
    }
    return false;
}

auto StmtReferencesClosure(const Stmt& st, const std::unordered_set<std::string_view>& closures) -> bool
{
    for (const auto* e : {st.m_Expr.Get(), st.m_Condition.Get(), st.m_Place.Get()})
    {
        if (e && ExprReferencesClosure(*e, closures))
        {
            return true;
        }
    }
    for (const auto& child : st.m_Statements)
    {
        if (child && StmtReferencesClosure(*child, closures))
        {
            return true;
        }
    }
    for (const Stmt* child : {st.m_Body.Get(), st.m_Otherwise.Get(), st.m_Init.Get(), st.m_Increment.Get()})
    {
        if (child && StmtReferencesClosure(*child, closures))
        {
            return true;
        }
    }
    return false;
}

auto UnitPlainReferencesClosure(const std::vector<Function>& functions,
                                const std::vector<SummaryFunction>& candidateFns) -> bool
{
    std::unordered_set<std::string_view> closures;
    std::vector<Span> closureSpans;
    for (const auto& f : functions)
    {
        if (!f.m_Closure)
        {
            continue;
        }
        if (!f.m_Name.empty())
        {
            closures.insert(f.m_Name);
        }
        if (f.m_Span.m_Start < f.m_Span.m_End)
        {
            closureSpans.push_back(f.m_Span);
        }
    }
    if (closures.empty() && closureSpans.empty())
    {
        return false;
    }
    for (const auto& r : candidateFns)
    {
        if (r.m_Index >= functions.size())
        {
            continue;
        }
        const auto& f = functions[r.m_Index];
        if (f.m_Span.m_Start < f.m_Span.m_End)
        {
            for (const Span& cSpan : closureSpans)
            {
                if (cSpan.m_Start >= f.m_Span.m_Start && cSpan.m_End <= f.m_Span.m_End)
                {
                    return true;
                }
            }
        }
        if (!closures.empty() && f.m_Body && StmtReferencesClosure(*f.m_Body, closures))
        {
            return true;
        }
    }
    return false;
}
auto RecordedEffectKey(const RecordedEffect& fx) -> std::string
{
    std::string key;
    key.reserve(fx.m_Primary.size() + fx.m_Member.size() + 32);
    key.push_back(static_cast<char>(fx.m_Kind));
    key += ':';
    key += std::to_string(fx.m_Primary.size()) + ':' + fx.m_Primary;
    key += std::to_string(fx.m_Member.size()) + ':' + fx.m_Member;
    key += std::to_string(fx.m_Args.size()) + ':';
    for (const auto& arg : fx.m_Args)
    {
        key += std::to_string(arg.size()) + ':' + arg;
    }
    return key;
}
} // namespace

void BodySummaries::Begin(const Program& program)
{
    m_Observations.clear();
    if (m_Trace)
    {
        m_Observations.resize(program.m_Units.size());
    }
    m_Used.assign(program.m_Units.size(), nullptr);
    m_Predict.assign(program.m_Units.size(), Digest{});
    m_StdPredict.assign(program.m_Units.size(), Digest{});
    m_UsedStd.assign(program.m_Units.size(), 0);
    m_Tainted.assign(program.m_Units.size(), 0);
    m_Recorded.assign(program.m_Units.size(), {});
    m_RecordedKeys.assign(program.m_Units.size(), {});
    m_RecordedSurfaceDeps.assign(program.m_Units.size(), {});
    m_ReplayedInstanceCalls.assign(program.m_Units.size(), {});
    m_ReplayedFnInstanceCalls.clear();
    m_PendingEffects.clear();
    m_CurrentPlainFn.clear();
    m_RecordingPlain = false;
    m_ReplayingEffects = false;
    m_CaptureFailed = false;
    m_EffectScopeDepth = 0;
    m_ScopeEntryReg = 0;
    m_ScopeRegDelta = 0;
    m_SkippedUnits = 0;
    m_StdSkippedUnits = 0;
    m_SplitSurfaceCutoffs = 0;
    m_SplitSurfaceInvalidations = 0;
    m_LazyParsed = 0;
    m_Taken.clear();
    m_StdTaken.clear();
    m_UnitBySkey.clear();
    m_CurrentSurfaceStates.clear();
}

auto BodySummaries::SourceKey(const Source& source) const -> const Digest&
{
    {
        const std::lock_guard k_Guard(m_SourceKeysLock);
        const auto k_Found = m_SourceKeys.find(&source);
        if (k_Found != m_SourceKeys.end())
        {
            return k_Found->second;
        }
    }
    // Hashed outside the lock (the whole text): prefetch workers hash their files
    // in parallel. Node-based map: the returned reference survives later inserts.
    const Digest k_Key = SummarySourceKey(m_Secret, m_Context, source);
    const std::lock_guard k_Guard(m_SourceKeysLock);
    return m_SourceKeys.emplace(&source, k_Key).first->second;
}

auto BodySummaries::StdSourceKey(const Source& source) const -> const Digest&
{
    {
        const std::lock_guard k_Guard(m_SourceKeysLock);
        const auto k_Found = m_StdSourceKeys.find(&source);
        if (k_Found != m_StdSourceKeys.end())
        {
            return k_Found->second;
        }
    }
    const Digest k_Key = SummarySourceKey(m_Secret, m_StdContext, source);
    const std::lock_guard k_Guard(m_SourceKeysLock);
    return m_StdSourceKeys.emplace(&source, k_Key).first->second;
}

void BodySummaries::ForgetSource(const Source& source) const
{
    const std::lock_guard k_Guard(m_SourceKeysLock);
    m_SourceKeys.erase(&source);
    m_StdSourceKeys.erase(&source);
}

void BodySummaries::ClearSourceKeys() const
{
    const std::lock_guard k_Guard(m_SourceKeysLock);
    m_SourceKeys.clear();
    m_StdSourceKeys.clear();
}

auto BodySummaries::SkippedBodies(const Source& source) const -> std::vector<Span>
{
    std::vector<Span> spans;
    if (!m_Read || (m_BySource.empty() && m_StdBySource.empty()))
    {
        return spans;
    }
    const UnitSummary* matched = nullptr;
    if (!m_BySource.empty())
    {
        const auto k_Found = m_BySource.find(DigestBytes(SourceKey(source)));
        if (k_Found != m_BySource.end())
        {
            matched = k_Found->second;
        }
    }
    if (!matched && !m_StdBySource.empty() && !m_StdContext.empty())
    {
        const auto k_Found = m_StdBySource.find(DigestBytes(StdSourceKey(source)));
        if (k_Found != m_StdBySource.end())
        {
            matched = k_Found->second;
        }
    }
    if (!matched)
    {
        return spans;
    }
    for (const auto& f : matched->m_Functions)
    {
        if (f.m_BodyEnd != 0)
        {
            spans.push_back({f.m_BodyStart, f.m_BodyEnd});
        }
    }
    // Function order need not be source order; overlapping or out-of-file spans
    // make the loader's LexSkipping refuse them (a full parse follows).
    std::sort(spans.begin(), spans.end(),
              [](const Span& a, const Span& b)
              {
                  return a.m_Start < b.m_Start;
              });
    return spans;
}

auto BodySummaries::EnterUnit(Program& program, std::size_t index,
                              bool (&parseLazyBody)(Source&, Function&, LanguageMode))
    -> std::expected<void, SummaryStale>
{
    m_Current = index;
    if (index < m_Used.size())
    {
        if (auto takenOk = TakeSummary(program, index); !takenOk)
        {
            return takenOk;
        }
    }
    if (index >= program.m_Units.size())
    {
        return {};
    }
    // Every lazy body the taken summary (if any) does not skip runs after all
    // (a4b: a skipped unit's copied functions too). They parsed alone when
    // recorded, from the same bytes; a refusal now means the summary lied (or the
    // parser changed under one compiler identity): rerun with summaries off.
    auto& unit = *program.m_Units[index];
    const AstArenaScope k_ArenaScope(EnsureArena(unit.m_Module).get());
    bool (*const k_ParseLazy)(Source&, Function&, LanguageMode) = &parseLazyBody;
    for (auto& f : unit.m_Module.m_Functions)
    {
        if (f.m_LazyBody.m_End == 0 || f.m_SummarySkipped || (m_CapturePerFn && !m_Read && unit.m_ShippedStd))
        {
            continue;
        }
        if (!k_ParseLazy(*unit.m_Source, f, unit.m_Module.m_LanguageMode))
        {
            return std::unexpected(SummaryStale{});
        }
        ++m_LazyParsed;
    }
    return {};
}

auto BodySummaries::TakeSummary(Program& program, std::size_t index) -> std::expected<void, SummaryStale>
{
    auto* observed = m_Trace ? &m_Observations[index] : nullptr;
    if (observed)
    {
        observed->m_Lookup = m_Miss;
    }
    const std::string k_UnitDigest = UnitInputDigest(program, index);
    {
        Hasher hasher(m_Secret);
        hasher.Update("agni-summary-predict-1\n");
        hasher.Update(std::to_string(m_Context.size()) + "\n").Update(m_Context);
        hasher.Update(k_UnitDigest);
        m_Predict[index] = hasher.GetDigest();
    }
    const bool k_IsStd = index < program.m_Units.size() && program.m_Units[index]->m_ShippedStd;
    if (k_IsStd && !m_StdContext.empty())
    {
        Hasher hasher(m_Secret);
        hasher.Update("agni-summary-predict-1\n");
        hasher.Update(std::to_string(m_StdContext.size()) + "\n").Update(m_StdContext);
        hasher.Update(k_UnitDigest);
        m_StdPredict[index] = hasher.GetDigest();
    }
    if (!m_Read)
    {
        return {};
    }
    bool lastSurfaceMiss = false;
    const auto k_TryApply = [&](const UnitSummary* candidate, const std::unordered_set<std::string>& takenSet,
                                bool fromStd) -> std::expected<bool, SummaryStale>
    {
        lastSurfaceMiss = false;
        if (!candidate)
        {
            return false;
        }
        auto& functions = program.m_Units[index]->m_Module.m_Functions;
        const auto& candidateFns = candidate->m_Functions;
        for (const auto& r : candidateFns)
        {
            if (r.m_Index >= functions.size())
            {
                if (observed)
                {
                    observed->m_Lookup = "function_mismatch";
                }
                return false;
            }
            const auto& f = functions[r.m_Index];
            if (!SummaryPlainFunction(f) || r.m_Name != f.m_LinkName ||
                (!r.m_Replaces.empty() && r.m_Replaces.size() != f.m_Parameters.size()))
            {
                if (observed)
                {
                    observed->m_Lookup = "function_mismatch";
                }
                return false;
            }
        }
        if (UnitPlainReferencesClosure(functions, candidateFns))
        {
            if (observed)
            {
                observed->m_Lookup = "closure";
            }
            return false;
        }
        for (const auto& dep : candidate->m_Deps)
        {
            if (!takenSet.contains(DigestBytes(dep)))
            {
                if (observed)
                {
                    observed->m_Lookup = "dependency_miss";
                }
                return false;
            }
        }
        if (!candidate->m_SurfaceDeps.empty() && !SurfaceDepsSatisfied(*candidate, m_CurrentSurfaceStates))
        {
            lastSurfaceMiss = true;
            if (observed)
            {
                observed->m_Lookup = "surface_miss";
            }
            return false;
        }
        if (candidate->m_Effects.size() > k_SummaryEffectLimit || (!candidate->m_Effects.empty() && !m_ReplayEffect))
        {
            return std::unexpected(SummaryStale{});
        }
        struct ReplayGuard
        {
            bool& m_Flag;
            explicit ReplayGuard(bool& f) : m_Flag(f)
            {
                m_Flag = true;
            }
            ~ReplayGuard()
            {
                m_Flag = false;
            }
        };
        {
            const ReplayGuard k_Guard(m_ReplayingEffects);
            for (const auto& fx : candidate->m_Effects)
            {
                if (!ValidateRecordedEffect(fx) || !m_ReplayEffect(fx))
                {
                    return std::unexpected(SummaryStale{});
                }
            }
        }
        if (index < m_Recorded.size())
        {
            m_Recorded[index] = candidate->m_Effects;
            if (index < m_RecordedKeys.size())
            {
                auto& keys = m_RecordedKeys[index];
                keys.clear();
                keys.reserve(candidate->m_Effects.size());
                for (const auto& fx : candidate->m_Effects)
                {
                    keys.insert(RecordedEffectKey(fx));
                }
            }
        }
        if (index < m_RecordedSurfaceDeps.size())
        {
            m_RecordedSurfaceDeps[index] = candidate->m_SurfaceDeps;
        }
        for (const auto& sd : candidate->m_SurfaceDeps)
        {
            if (const auto k_Sit = m_UnitBySkey.find(DigestBytes(sd.m_UnitKey)); k_Sit != m_UnitBySkey.end())
            {
                RecordConsumedSurface(program, index, k_Sit->second, sd.m_ConsumedMask);
            }
        }
        m_Used[index] = candidate;
        if (observed)
        {
            observed->m_Lookup = fromStd ? "std_hit" : "local_hit";
        }
        ++m_SkippedUnits;
        if (fromStd)
        {
            m_UsedStd[index] = 1;
            ++m_StdSkippedUnits;
        }
        m_Taken.insert(DigestBytes(m_Predict[index]));
        if (k_IsStd && !m_StdContext.empty())
        {
            m_StdTaken.insert(DigestBytes(m_StdPredict[index]));
        }
        for (const auto& r : candidateFns)
        {
            functions[r.m_Index].m_SummarySkipped = true;
        }
        return true;
    };
    const auto k_RefreshSurfaceStates = [&](const UnitSummary& candidate)
    {
        // Unit identities are stable during the body pass. Surface values can still
        // change, so reread each candidate's dependencies before testing its masks.
        if (m_UnitBySkey.empty())
        {
            m_UnitBySkey.reserve(program.m_Units.size());
            for (size_t u = 0; u < program.m_Units.size(); ++u)
            {
                m_UnitBySkey[DigestBytes(UnitSurfaceKey(program, u))] = u;
            }
        }
        const Digest k_SelfKey = UnitSelfCtxKey(m_Secret, *program.m_Units[index]);
        const Digest k_SelfVal = UnitSelfInputsVal(program, index);
        m_CurrentSurfaceStates[DigestBytes(k_SelfKey)] = {SplitSurfaceHash{k_SelfVal, {}, {}, {}}, false};
        for (const auto& sd : candidate.m_SurfaceDeps)
        {
            const auto k_It = m_UnitBySkey.find(DigestBytes(sd.m_UnitKey));
            if (k_It != m_UnitBySkey.end() && k_It->second != index)
            {
                RefreshUnitSurfaceState(*this, program, k_It->second);
            }
        }
    };
    const auto k_AnyUpstreamFacetChanged = [&](const UnitSummary& s) -> bool
    {
        for (const auto& sd : s.m_SurfaceDeps)
        {
            const std::string k_Key = DigestBytes(sd.m_UnitKey);
            if (!m_UnitBySkey.contains(k_Key))
            {
                continue;
            }
            const auto k_It = m_CurrentSurfaceStates.find(k_Key);
            if (k_It != m_CurrentSurfaceStates.end() &&
                (sd.m_ReplaceBit != k_It->second.second ||
                 SplitSurfaceChangedMask(sd.m_Surface, k_It->second.first) != 0))
            {
                return true;
            }
        }
        return false;
    };
    if (const auto k_Found = m_ByPredict.find(DigestBytes(m_Predict[index])); k_Found != m_ByPredict.end())
    {
        if (k_Found->second && !k_Found->second->m_SurfaceDeps.empty())
        {
            k_RefreshSurfaceStates(*k_Found->second);
        }
        const auto k_Applied = k_TryApply(k_Found->second, m_Taken, false);
        if (!k_Applied)
        {
            return std::unexpected(k_Applied.error());
        }
        if (*k_Applied)
        {
            if (k_Found->second && k_AnyUpstreamFacetChanged(*k_Found->second))
            {
                ++m_SplitSurfaceCutoffs;
            }
            return {};
        }
    }
    if (!m_BySource.empty() && index < program.m_Units.size() && program.m_Units[index]->m_Source)
    {
        if (const auto k_Found = m_BySource.find(DigestBytes(SourceKey(*program.m_Units[index]->m_Source)));
            k_Found != m_BySource.end() && k_Found->second && !k_Found->second->m_SurfaceDeps.empty())
        {
            k_RefreshSurfaceStates(*k_Found->second);
            const auto k_Applied = k_TryApply(k_Found->second, m_Taken, false);
            if (!k_Applied)
            {
                return std::unexpected(k_Applied.error());
            }
            if (*k_Applied)
            {
                ++m_SplitSurfaceCutoffs;
                return {};
            }
            if (lastSurfaceMiss)
            {
                ++m_SplitSurfaceInvalidations;
            }
        }
    }
    if (k_IsStd && !m_StdContext.empty() && !m_StdByPredict.empty())
    {
        if (const auto k_Found = m_StdByPredict.find(DigestBytes(m_StdPredict[index])); k_Found != m_StdByPredict.end())
        {
            if (k_Found->second && !k_Found->second->m_SurfaceDeps.empty())
            {
                k_RefreshSurfaceStates(*k_Found->second);
            }
            const auto k_Applied = k_TryApply(k_Found->second, m_StdTaken, true);
            if (!k_Applied)
            {
                return std::unexpected(k_Applied.error());
            }
        }
    }
    return {};
}

auto VerifyPostBorrowSurfaces(const Program& program) -> std::expected<void, SummaryStale>
{
    auto* summaries = program.m_BodySummaries;
    if (!summaries || summaries->m_SkippedUnits == 0)
    {
        return {};
    }
    for (size_t u = 0; u < program.m_Units.size(); ++u)
    {
        RefreshUnitSurfaceState(*summaries, program, u);
    }
    std::vector<const Unit*> skippedUnits;
    for (size_t u = 0; u < program.m_Units.size(); ++u)
    {
        if (!summaries->Skips(u))
        {
            continue;
        }
        skippedUnits.push_back(program.m_Units[u].get());
        const auto* used = summaries->m_Used[u];
        if (used && !used->m_SurfaceDeps.empty() && !SurfaceDepsSatisfied(*used, summaries->m_CurrentSurfaceStates))
        {
            return std::unexpected(SummaryStale{});
        }
    }
    const auto k_HasSkippedPeer = [&](const Unit& unit)
    {
        return std::ranges::any_of(skippedUnits,
                                   [&](const Unit* skipped)
                                   {
                                       return skipped && SamePackage(*skipped, unit);
                                   });
    };
    // Index loaded summaries by their path-stable `unit_self_ctx_key` stored in
    // `surface_deps` so adding, deleting, or reordering functions never hides an
    // inferred view change.
    std::unordered_map<std::string, const UnitSummary*> loadedBySelfKey;
    for (const auto& prevU : summaries->m_Loaded.m_Units)
    {
        for (const auto& sd : prevU.m_SurfaceDeps)
        {
            loadedBySelfKey.try_emplace(DigestBytes(sd.m_UnitKey), &prevU);
        }
    }
    for (size_t u = 0; u < program.m_Units.size(); ++u)
    {
        if (summaries->Skips(u) || !program.m_Units[u] || program.m_Units[u]->m_ShippedStd ||
            program.m_Units[u]->m_SnapshotHydrated || !program.m_Units[u]->m_Source ||
            !k_HasSkippedPeer(*program.m_Units[u]))
        {
            continue;
        }
        const auto& unit = *program.m_Units[u];
        const Digest k_SelfKey = UnitSelfCtxKey(summaries->m_Secret, unit);
        const auto k_PrevIt = loadedBySelfKey.find(DigestBytes(k_SelfKey));
        if (k_PrevIt == loadedBySelfKey.end() || !k_PrevIt->second)
        {
            const auto k_HasReceiverMethod = [](const Function& f)
            {
                return f.m_Receiver || f.m_InferredReceiverView.m_Active ||
                       (!f.m_Parameters.empty() && f.m_Parameters[0].m_Name == "self");
            };
            for (auto& f : unit.m_Module.m_Functions)
            {
                if (k_HasReceiverMethod(f))
                {
                    return std::unexpected(SummaryStale{});
                }
            }
            for (const auto& fp : unit.m_Module.m_SynthesizedMethods)
            {
                if (fp && k_HasReceiverMethod(*fp))
                {
                    return std::unexpected(SummaryStale{});
                }
            }
            continue;
        }
        const auto& prevU = *k_PrevIt->second;
        const auto k_MakeKey = [](bool synth, std::string_view linkName)
        {
            std::string k;
            k.reserve(linkName.size() + 2);
            k.push_back(synth ? '1' : '0');
            k.push_back(':');
            k.append(linkName);
            return k;
        };
        std::unordered_map<std::string, ReceiverView> prevMap;
        for (const auto& iv : prevU.m_InferredViews)
        {
            if (!iv.m_LinkName.empty())
            {
                prevMap.emplace(k_MakeKey(iv.m_IsSynthesized, iv.m_LinkName), iv.m_View);
            }
        }
        std::unordered_set<std::string> matchedPrev;
        const ReceiverView k_EmptyRv{};
        for (auto& f : unit.m_Module.m_Functions)
        {
            const std::string k_K = k_MakeKey(false, f.m_LinkName);
            const auto k_It = prevMap.find(k_K);
            if (k_It != prevMap.end())
            {
                matchedPrev.insert(k_K);
            }
            const ReceiverView& oldRv = (k_It != prevMap.end()) ? k_It->second : k_EmptyRv;
            if (!ReceiverViewsEqualEntries(f.m_InferredReceiverView, oldRv))
            {
                return std::unexpected(SummaryStale{});
            }
        }
        for (const auto& fp : unit.m_Module.m_SynthesizedMethods)
        {
            if (!fp)
            {
                continue;
            }
            const std::string k_K = k_MakeKey(true, fp->m_LinkName);
            const auto k_It = prevMap.find(k_K);
            if (k_It != prevMap.end())
            {
                matchedPrev.insert(k_K);
            }
            const ReceiverView& oldRv = (k_It != prevMap.end()) ? k_It->second : k_EmptyRv;
            if (!ReceiverViewsEqualEntries(fp->m_InferredReceiverView, oldRv))
            {
                return std::unexpected(SummaryStale{});
            }
        }
        if (matchedPrev.size() != prevMap.size())
        {
            return std::unexpected(SummaryStale{});
        }
    }
    return {};
}

auto CollectSummaryCopies(const Program& program, const Partition& cgus,
                          const std::vector<std::optional<std::vector<std::string>>>& callees) -> SummaryCopies
{
    SummaryCopies copies;
    copies.m_Deps.resize(program.m_Units.size());
    if (!cgus.m_CrossUnitInline)
    {
        return copies;
    }
    for (size_t i = 0; i < callees.size() && i < cgus.m_Cgus.size(); ++i)
    {
        const auto& optCallees = callees[i];
        if (!optCallees)
        {
            continue;
        }
        const size_t k_Unit = cgus.m_Cgus[i].m_Unit;
        for (const auto& entry : *optCallees)
        {
            const auto [k_Name, k_LoopHot] = DecodeCrossUnitCallee(entry);
            const auto k_Found = cgus.m_Functions.find(k_Name);
            if (k_Found == cgus.m_Functions.end())
            {
                continue;
            }
            const auto k_From = CopiedFrom(cgus, *k_Found->second, k_LoopHot, 0);
            if (!k_From || *k_From == k_Unit || *k_From >= copies.m_Deps.size())
            {
                continue;
            }
            copies.m_Copied.push_back(k_Found->second);
            if (k_Unit < copies.m_Deps.size())
            {
                copies.m_Deps[k_Unit].push_back(*k_From);
            }
        }
    }
    for (auto& deps : copies.m_Deps)
    {
        std::sort(deps.begin(), deps.end());
        deps.erase(std::unique(deps.begin(), deps.end()), deps.end());
    }
    std::sort(copies.m_Copied.begin(), copies.m_Copied.end(), std::less<>{});
    copies.m_Copied.erase(std::unique(copies.m_Copied.begin(), copies.m_Copied.end()), copies.m_Copied.end());
    return copies;
}

auto SummaryCopies::Has(const Function* f) const -> bool
{
    return std::binary_search(m_Copied.begin(), m_Copied.end(), f, std::less<>{});
}

auto CollectSummaries(const Program& program, const std::vector<std::string>& inputs, const SummaryCopies* copies)
    -> SummaryFile
{
    SummaryFile file;
    auto* summaries = program.m_BodySummaries;
    if (!summaries || inputs.size() != program.m_Units.size())
    {
        return file;
    }
    std::unordered_map<std::string, size_t> sToIdx;
    std::unordered_map<std::string, bool> seen;
    std::unordered_map<std::string, bool> seenSource;
    for (size_t index = 0; index < program.m_Units.size(); ++index)
    {
        auto* observed = summaries->m_Trace ? &summaries->m_Observations[index] : nullptr;
        const auto k_Reject = [&](std::string_view reason)
        {
            if (observed)
            {
                observed->m_Collection = reason;
            }
        };
        if (program.m_Units[index]->m_SnapshotHydrated)
        {
            k_Reject("snapshot");
            continue;
        }
        if (summaries->m_Tainted[index])
        {
            k_Reject("tainted");
            continue;
        }
        if (inputs[index].size() != k_HashSize)
        {
            k_Reject("invalid_input");
            continue;
        }
        if (!seen.emplace(DigestBytes(summaries->m_Predict[index]), true).second)
        {
            k_Reject("duplicate_prediction");
            continue;
        }
        UnitSummary unit;
        unit.m_Predict = summaries->m_Predict[index];
        std::copy(inputs[index].begin(), inputs[index].end(), unit.m_Input.begin());
        unit.m_Source = summaries->SourceKey(*program.m_Units[index]->m_Source);
        if (!seenSource.emplace(DigestBytes(unit.m_Source), true).second)
        {
            k_Reject("duplicate_source");
            continue;
        }
        const auto& functions = program.m_Units[index]->m_Module.m_Functions;
        if (functions.size() > k_SummaryFunctionLimit || file.m_Units.size() >= k_SummaryUnitLimit)
        {
            k_Reject("limit");
            continue;
        }
        bool fits = true;
        for (size_t i = 0; i < functions.size(); ++i)
        {
            const auto& f = functions[i];
            if (const auto k_Reason = SummaryExclusion(f); !k_Reason.empty())
            {
                if (observed)
                {
                    ++observed->m_Excluded[k_Reason];
                }
                continue;
            }
            // a4b: another CGU lowered a copy of this body; the next build checks it
            // again.
            if (copies && copies->Has(&f))
            {
                if (observed)
                {
                    ++observed->m_Excluded["copied"];
                }
                continue;
            }
            // A record the parser would refuse would refuse the whole file: leave the
            // unit out.
            if (f.m_Parameters.size() > k_SummaryParameterLimit || f.m_LinkName.size() > k_SummaryNameLimit ||
                f.m_LinkName.find('\n') != std::string::npos)
            {
                fits = false;
                k_Reject("limit");
                break;
            }
            SummaryFunction function;
            function.m_Index = static_cast<uint32_t>(i);
            function.m_Name = f.m_LinkName;
            if (std::find(f.m_ReplacesParameters.begin(), f.m_ReplacesParameters.end(), true) !=
                f.m_ReplacesParameters.end())
            {
                function.m_Replaces = f.m_ReplacesParameters;
            }
            // Slice 2: a body still lazy keeps its span; a parsed one records its
            // span when it parses alone exactly as in the file
            // (Function::body_portable).
            Span body{};
            if (f.m_LazyBody.m_End != 0)
            {
                body = f.m_LazyBody;
            }
            else if (f.m_BodyPortable && f.m_Body)
            {
                body = f.m_Body->m_Span;
            }
            if (body.m_Start < body.m_End && body.m_End <= k_SummaryOffsetLimit)
            {
                function.m_BodyStart = static_cast<uint32_t>(body.m_Start);
                function.m_BodyEnd = static_cast<uint32_t>(body.m_End);
            }
            unit.m_Functions.push_back(std::move(function));
        }
        if (fits && UnitPlainReferencesClosure(functions, unit.m_Functions))
        {
            fits = false;
            k_Reject("closure");
        }
        if (copies && index < copies->m_Deps.size())
        {
            for (const size_t k_Dep : copies->m_Deps[index])
            {
                if (k_Dep < summaries->m_Predict.size())
                {
                    unit.m_Deps.push_back(summaries->m_Predict[k_Dep]);
                }
            }
            std::sort(unit.m_Deps.begin(), unit.m_Deps.end());
            unit.m_Deps.erase(std::unique(unit.m_Deps.begin(), unit.m_Deps.end()), unit.m_Deps.end());
        }
        if (index < summaries->m_Recorded.size())
        {
            const auto& fx = summaries->m_Recorded[index];
            if (fx.size() > k_SummaryEffectLimit || !std::all_of(fx.begin(), fx.end(), ValidateRecordedEffect))
            {
                fits = false;
                k_Reject("limit");
            }
            else
            {
                unit.m_Effects = fx;
            }
        }
        if (fits)
        {
            if (summaries->Skips(index) && index < summaries->m_RecordedSurfaceDeps.size() &&
                !summaries->m_RecordedSurfaceDeps[index].empty())
            {
                unit.m_SurfaceDeps = summaries->m_RecordedSurfaceDeps[index];
                // Refresh upstream split surfaces/replace_bits in case non-skipped
                // upstream had non-invalidating edits (e.g. non-inline fn body edit).
                if (sToIdx.empty())
                {
                    sToIdx.reserve(program.m_Units.size());
                    for (size_t u = 0; u < program.m_Units.size(); ++u)
                    {
                        sToIdx.emplace(DigestBytes(UnitSurfaceKey(program, u)), u);
                    }
                }
                const Digest k_SelfKey = UnitSelfCtxKey(summaries->m_Secret, *program.m_Units[index]);
                for (auto& sd : unit.m_SurfaceDeps)
                {
                    if (DigestEqual(sd.m_UnitKey, k_SelfKey))
                    {
                        sd.m_Surface = {UnitSelfInputsVal(program, index), {}, {}, {}};
                    }
                    else if (const auto k_It = sToIdx.find(DigestBytes(sd.m_UnitKey)); k_It != sToIdx.end())
                    {
                        const auto k_SplitRes = UnitSplitSurfaceHash(program, k_It->second);
                        if (!k_SplitRes)
                        {
                            std::fprintf(stderr, "internal error: %s\n", k_SplitRes.error().c_str());
                            std::fflush(stderr);
                            std::abort();
                        }
                        sd.m_Surface = *k_SplitRes;
                        sd.m_ReplaceBit = UnitHasReplaceBit(program, k_It->second);
                    }
                }
            }
            else if (!program.m_Units[index]->m_ShippedStd)
            {
                if (index < program.m_ConsumedSurfaces.size())
                {
                    unit.m_SurfaceDeps.reserve(program.m_ConsumedSurfaces[index].size() + 1);
                    for (const auto& [k_Imp, k_Mask] : program.m_ConsumedSurfaces[index])
                    {
                        if (k_Imp == index || k_Imp >= program.m_Units.size() || !ValidSurfaceMask(k_Mask))
                        {
                            continue;
                        }
                        SurfaceDependency sd;
                        sd.m_UnitKey = UnitSurfaceKey(program, k_Imp);
                        sd.m_ConsumedMask = k_Mask;
                        sd.m_ReplaceBit = UnitHasReplaceBit(program, k_Imp);
                        const auto k_SplitRes = UnitSplitSurfaceHash(program, k_Imp);
                        if (!k_SplitRes)
                        {
                            std::fprintf(stderr, "internal error: %s\n", k_SplitRes.error().c_str());
                            std::fflush(stderr);
                            std::abort();
                        }
                        sd.m_Surface = *k_SplitRes;
                        if (!DigestEqual(sd.m_UnitKey, unit.m_Predict))
                        {
                            unit.m_SurfaceDeps.push_back(sd);
                        }
                    }
                }
                SurfaceDependency selfSd;
                selfSd.m_UnitKey = UnitSelfCtxKey(summaries->m_Secret, *program.m_Units[index]);
                selfSd.m_ConsumedMask = SurfaceFacetMask(SurfaceFacet::Decl);
                selfSd.m_ReplaceBit = false;
                selfSd.m_Surface = {UnitSelfInputsVal(program, index), {}, {}, {}};
                if (!DigestEqual(selfSd.m_UnitKey, unit.m_Predict))
                {
                    unit.m_SurfaceDeps.push_back(selfSd);
                }
                std::sort(unit.m_SurfaceDeps.begin(), unit.m_SurfaceDeps.end(),
                          [](const SurfaceDependency& a, const SurfaceDependency& b)
                          {
                              return a.m_UnitKey < b.m_UnitKey;
                          });
            }
            if (unit.m_SurfaceDeps.size() > k_SummaryUnitLimit)
            {
                fits = false;
                k_Reject("limit");
            }
        }
        if (fits)
        {
            unit.m_InferredViews = CollectUnitInferredViews(*program.m_Units[index]);
            file.m_Units.push_back(std::move(unit));
        }
    }
    return file;
}
} // namespace Agni
