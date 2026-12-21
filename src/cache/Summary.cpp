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
#include "model/Interface.hpp"
#include "model/Program.hpp"
#include "model/SummaryStale.hpp"
#include "model/SurfaceHash.hpp"
#include "model/Unit.hpp"
#include "partition/CrossUnit.hpp"
#include "partition/Partition.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni {
using cache_internal::DigestBytes;

bool SurfaceDepsSatisfied(
    const UnitSummary& importer,
    const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>&
        upstream_states) {
  for (const auto& dep : importer.m_SurfaceDeps) {
    const auto it = upstream_states.find(DigestBytes(dep.m_UnitKey));
    if (it == upstream_states.end()) {
      return false;
    }
    if (!SurfaceDependencyMatches(dep, it->second.first, it->second.second)) {
      return false;
    }
  }
  return true;
}

Digest ComputeImporterSummaryKey(const Digest& secret, std::string_view context,
                                 const Source& importer_source,
                                 const std::vector<SurfaceDependency>& deps) {
  Hasher hasher(secret);
  hasher.Update("crux-summary-importer-key-1\n");
  hasher.Update(std::to_string(context.size()) + '\n').Update(context);
  const Digest src_key = SummarySourceKey(secret, context, importer_source);
  hasher.Update(src_key.data(), src_key.size());
  const Digest dep_key = CombineConsumedSurfaceKey(secret, deps);
  hasher.Update(dep_key.data(), dep_key.size());
  return hasher.GetDigest();
}

Digest SummarySourceKey(const Digest& secret, std::string_view context,
                        const Source& source) {
  Hasher hasher(secret);
  hasher.Update("crux-summary-source-1\n");
  hasher.Update(std::to_string(context.size()) + "\n").Update(context);
  hasher.Update(std::to_string(source.m_Path.size()) + "\n").Update(source.m_Path);
  hasher.Update(std::to_string(source.m_Text.size()) + "\n").Update(source.m_Text);
  return hasher.GetDigest();
}

void BodySummaries::Index() {
  m_ByPredict.clear();
  m_BySource.clear();
  m_StdByPredict.clear();
  m_StdBySource.clear();
  if (!m_Read) {
    return;
  }
  for (const auto& unit : m_Loaded.m_Units) {
    m_ByPredict.emplace(DigestBytes(unit.m_Predict), &unit);
    m_BySource.emplace(DigestBytes(unit.m_Source), &unit);
  }
  for (const auto& unit : m_StdLoaded.m_Units) {
    m_StdByPredict.emplace(DigestBytes(unit.m_Predict), &unit);
    m_StdBySource.emplace(DigestBytes(unit.m_Source), &unit);
  }
}

namespace {
Digest UnitSelfCtxKey(const Digest& secret, const Unit& unit) {
  Hasher hasher(secret);
  hasher.Update("crux-sdep-self-key-1\n");
  const std::string& p = unit.m_Source ? unit.m_Source->m_Path : std::string{};
  hasher.Update(std::to_string(p.size()) + '\n').Update(p);
  return hasher.GetDigest();
}

Digest UnitSelfInputsVal(const Program& program, size_t index) {
  const auto& unit = *program.m_Units[index];
  Hasher hasher;
  hasher.Update("crux-sdep-self-val-1\n");
  auto put = [&](std::string_view sv) {
    hasher.Update(std::to_string(sv.size()) + '\n').Update(sv);
  };
  put(unit.m_Source ? unit.m_Source->m_Path : std::string_view{});
  put(unit.m_PackageId);
  put(unit.m_RuntimePath);
  put(unit.m_Module.m_Name);
  hasher.Update(std::to_string(unit.m_Embedded.size()) + '\n');
  for (const auto& f : unit.m_Embedded) {
    put(f.m_Path);
    const Digest d = HashBytes(f.m_Bytes);
    hasher.Update(d.data(), d.size());
  }
  hasher.Update(std::to_string(unit.m_Module.m_ConditionInputs.size()) + '\n');
  for (const auto& cond : unit.m_Module.m_ConditionInputs) {
    put(cond);
  }
  const auto identities_res = ImportedSymbolIdentities(program, index, false);
  if (!identities_res) {
    std::fprintf(stderr, "internal error: %s\n",
                 identities_res.error().c_str());
    std::fflush(stderr);
    std::abort();
  }
  put(*identities_res);
  return hasher.GetDigest();
}

bool ReceiverViewsEqualEntries(const ReceiverView& a, const ReceiverView& b) {
  if (a.m_Active != b.m_Active || a.m_Entries.size() != b.m_Entries.size()) {
    return false;
  }
  for (size_t i = 0; i < a.m_Entries.size(); ++i) {
    if (a.m_Entries[i].m_Exclusive != b.m_Entries[i].m_Exclusive ||
        a.m_Entries[i].m_FieldIndices != b.m_Entries[i].m_FieldIndices) {
      return false;
    }
  }
  return true;
}

std::vector<SummaryReceiverView> CollectUnitInferredViews(const Unit& unit) {
  std::vector<SummaryReceiverView> out;
  for (size_t i = 0; i < unit.m_Module.m_Functions.size(); ++i) {
    const auto& f = unit.m_Module.m_Functions[i];
    if (f.m_InferredReceiverView.m_Active && !f.m_LinkName.empty()) {
      out.push_back({static_cast<uint32_t>(i), false, f.m_LinkName,
                     f.m_InferredReceiverView});
    }
  }
  for (size_t i = 0; i < unit.m_Module.m_SynthesizedMethods.size(); ++i) {
    const auto& fp = unit.m_Module.m_SynthesizedMethods[i];
    if (fp && fp->m_InferredReceiverView.m_Active && !fp->m_LinkName.empty()) {
      out.push_back({static_cast<uint32_t>(i), true, fp->m_LinkName,
                     fp->m_InferredReceiverView});
    }
  }
  return out;
}

void RefreshUnitSurfaceState(BodySummaries& summaries, const Program& program,
                             size_t u) {
  if (u >= program.m_Units.size() || !program.m_Units[u]) {
    return;
  }
  const Digest skey = UnitSurfaceKey(program, u);
  const std::string raw_skey = DigestBytes(skey);
  summaries.m_UnitBySkey[raw_skey] = u;
  const auto split_res = UnitSplitSurfaceHash(program, u);
  if (!split_res) {
    std::fprintf(stderr, "internal error: %s\n", split_res.error().c_str());
    std::fflush(stderr);
    std::abort();
  }
  summaries.m_CurrentSurfaceStates[raw_skey] = {
      *split_res, UnitHasReplaceBit(program, u)};
  const Digest self_key = UnitSelfCtxKey(summaries.m_Secret, *program.m_Units[u]);
  const Digest self_val = UnitSelfInputsVal(program, u);
  summaries.m_CurrentSurfaceStates[DigestBytes(self_key)] = {
      SplitSurfaceHash{self_val, {}, {}, {}}, false};
}
}  // namespace

void BodySummaries::Begin(const Program& program) {
  m_Observations.clear();
  if (m_Trace) {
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

const Digest& BodySummaries::SourceKey(const Source& source) const {
  {
    const std::lock_guard guard(m_SourceKeysLock);
    const auto found = m_SourceKeys.find(&source);
    if (found != m_SourceKeys.end()) {
      return found->second;
    }
  }
  // Hashed outside the lock (the whole text): prefetch workers hash their files
  // in parallel. Node-based map: the returned reference survives later inserts.
  const Digest key = SummarySourceKey(m_Secret, m_Context, source);
  const std::lock_guard guard(m_SourceKeysLock);
  return m_SourceKeys.emplace(&source, key).first->second;
}

const Digest& BodySummaries::StdSourceKey(const Source& source) const {
  {
    const std::lock_guard guard(m_SourceKeysLock);
    const auto found = m_StdSourceKeys.find(&source);
    if (found != m_StdSourceKeys.end()) {
      return found->second;
    }
  }
  const Digest key = SummarySourceKey(m_Secret, m_StdContext, source);
  const std::lock_guard guard(m_SourceKeysLock);
  return m_StdSourceKeys.emplace(&source, key).first->second;
}

void BodySummaries::ForgetSource(const Source& source) const {
  const std::lock_guard guard(m_SourceKeysLock);
  m_SourceKeys.erase(&source);
  m_StdSourceKeys.erase(&source);
}

void BodySummaries::ClearSourceKeys() const {
  const std::lock_guard guard(m_SourceKeysLock);
  m_SourceKeys.clear();
  m_StdSourceKeys.clear();
}

std::vector<Span> BodySummaries::SkippedBodies(const Source& source) const {
  std::vector<Span> spans;
  if (!m_Read || (m_BySource.empty() && m_StdBySource.empty())) {
    return spans;
  }
  const UnitSummary* matched = nullptr;
  if (!m_BySource.empty()) {
    const auto found = m_BySource.find(DigestBytes(SourceKey(source)));
    if (found != m_BySource.end()) {
      matched = found->second;
    }
  }
  if (!matched && !m_StdBySource.empty() && !m_StdContext.empty()) {
    const auto found = m_StdBySource.find(DigestBytes(StdSourceKey(source)));
    if (found != m_StdBySource.end()) {
      matched = found->second;
    }
  }
  if (!matched) {
    return spans;
  }
  for (const auto& f : matched->m_Functions) {
    if (f.m_BodyEnd != 0) {
      spans.push_back({f.m_BodyStart, f.m_BodyEnd});
    }
  }
  // Function order need not be source order; overlapping or out-of-file spans
  // make the loader's LexSkipping refuse them (a full parse follows).
  std::sort(spans.begin(), spans.end(),
            [](const Span& a, const Span& b) { return a.m_Start < b.m_Start; });
  return spans;
}

std::expected<void, SummaryStale> BodySummaries::EnterUnit(
    Program& program, std::size_t index,
    bool (&parse_lazy_body)(Source&, Function&)) {
  m_Current = index;
  if (index < m_Used.size()) {
    if (auto taken_ok = TakeSummary(program, index); !taken_ok) {
      return taken_ok;
    }
  }
  if (index >= program.m_Units.size()) {
    return {};
  }
  // Every lazy body the taken summary (if any) does not skip runs after all
  // (a4b: a skipped unit's copied functions too). They parsed alone when
  // recorded, from the same bytes; a refusal now means the summary lied (or the
  // parser changed under one compiler identity): rerun with summaries off.
  auto& unit = *program.m_Units[index];
  AstArenaScope arena_scope(EnsureArena(unit.m_Module).get());
  for (auto& f : unit.m_Module.m_Functions) {
    if (f.m_LazyBody.m_End == 0 || f.m_SummarySkipped) {
      continue;
    }
    if (!parse_lazy_body(*unit.m_Source, f)) {
      return std::unexpected(SummaryStale{});
    }
    ++m_LazyParsed;
  }
  return {};
}

std::expected<void, SummaryStale> BodySummaries::TakeSummary(
    Program& program, std::size_t index) {
  auto* observed = m_Trace ? &m_Observations[index] : nullptr;
  if (observed) {
    observed->m_Lookup = m_Miss;
  }
  const std::string unit_digest = UnitInputDigest(program, index);
  {
    Hasher hasher(m_Secret);
    hasher.Update("crux-summary-predict-1\n");
    hasher.Update(std::to_string(m_Context.size()) + "\n").Update(m_Context);
    hasher.Update(unit_digest);
    m_Predict[index] = hasher.GetDigest();
  }
  const bool is_std =
      index < program.m_Units.size() && program.m_Units[index]->m_ShippedStd;
  if (is_std && !m_StdContext.empty()) {
    Hasher hasher(m_Secret);
    hasher.Update("crux-summary-predict-1\n");
    hasher.Update(std::to_string(m_StdContext.size()) + "\n")
        .Update(m_StdContext);
    hasher.Update(unit_digest);
    m_StdPredict[index] = hasher.GetDigest();
  }
  if (!m_Read) {
    return {};
  }
  bool last_surface_miss = false;
  auto try_apply = [&](const UnitSummary* candidate,
                       const std::unordered_set<std::string>& taken_set,
                       bool from_std) -> std::expected<bool, SummaryStale> {
    last_surface_miss = false;
    if (!candidate) {
      return false;
    }
    auto& functions = program.m_Units[index]->m_Module.m_Functions;
    const auto& candidate_fns = candidate->m_Functions;
    for (const auto& r : candidate_fns) {
      if (r.m_Index >= functions.size()) {
        if (observed) {
          observed->m_Lookup = "function_mismatch";
        }
        return false;
      }
      const auto& f = functions[r.m_Index];
      if (!SummaryPlainFunction(f) || r.m_Name != f.m_LinkName ||
          (!r.m_Replaces.empty() && r.m_Replaces.size() != f.m_Parameters.size())) {
        if (observed) {
          observed->m_Lookup = "function_mismatch";
        }
        return false;
      }
    }
    for (const auto& dep : candidate->m_Deps) {
      if (!taken_set.contains(DigestBytes(dep))) {
        if (observed) {
          observed->m_Lookup = "dependency_miss";
        }
        return false;
      }
    }
    if (!candidate->m_SurfaceDeps.empty() &&
        !SurfaceDepsSatisfied(*candidate, m_CurrentSurfaceStates)) {
      last_surface_miss = true;
      if (observed) {
        observed->m_Lookup = "surface_miss";
      }
      return false;
    }
    if (candidate->m_Effects.size() > k_SummaryEffectLimit ||
        (!candidate->m_Effects.empty() && !m_ReplayEffect)) {
      return std::unexpected(SummaryStale{});
    }
    struct ReplayGuard {
      bool& flag;
      explicit ReplayGuard(bool& f) : flag(f) { flag = true; }
      ~ReplayGuard() { flag = false; }
    };
    {
      const ReplayGuard guard(m_ReplayingEffects);
      for (const auto& fx : candidate->m_Effects) {
        if (!ValidateRecordedEffect(fx) || !m_ReplayEffect(fx)) {
          return std::unexpected(SummaryStale{});
        }
      }
    }
    if (index < m_Recorded.size()) {
      m_Recorded[index] = candidate->m_Effects;
    }
    if (index < m_RecordedSurfaceDeps.size()) {
      m_RecordedSurfaceDeps[index] = candidate->m_SurfaceDeps;
    }
    for (const auto& sd : candidate->m_SurfaceDeps) {
      if (const auto sit = m_UnitBySkey.find(DigestBytes(sd.m_UnitKey));
          sit != m_UnitBySkey.end()) {
        RecordConsumedSurface(program, index, sit->second, sd.m_ConsumedMask);
      }
    }
    m_Used[index] = candidate;
    if (observed) {
      observed->m_Lookup = from_std ? "std_hit" : "local_hit";
    }
    ++m_SkippedUnits;
    if (from_std) {
      m_UsedStd[index] = 1;
      ++m_StdSkippedUnits;
    }
    m_Taken.insert(DigestBytes(m_Predict[index]));
    if (is_std && !m_StdContext.empty()) {
      m_StdTaken.insert(DigestBytes(m_StdPredict[index]));
    }
    for (const auto& r : candidate_fns) {
      functions[r.m_Index].m_SummarySkipped = true;
    }
    return true;
  };
  auto refresh_surface_states = [&](const UnitSummary& candidate) {
    // Unit identities are stable during the body pass. Surface values can still
    // change, so reread each candidate's dependencies before testing its masks.
    if (m_UnitBySkey.empty()) {
      m_UnitBySkey.reserve(program.m_Units.size());
      for (size_t u = 0; u < program.m_Units.size(); ++u) {
        m_UnitBySkey[DigestBytes(UnitSurfaceKey(program, u))] = u;
      }
    }
    const Digest self_key = UnitSelfCtxKey(m_Secret, *program.m_Units[index]);
    const Digest self_val = UnitSelfInputsVal(program, index);
    m_CurrentSurfaceStates[DigestBytes(self_key)] = {
        SplitSurfaceHash{self_val, {}, {}, {}}, false};
    for (const auto& sd : candidate.m_SurfaceDeps) {
      const auto it = m_UnitBySkey.find(DigestBytes(sd.m_UnitKey));
      if (it != m_UnitBySkey.end() && it->second != index) {
        RefreshUnitSurfaceState(*this, program, it->second);
      }
    }
  };
  auto any_upstream_facet_changed = [&](const UnitSummary& s) -> bool {
    for (const auto& sd : s.m_SurfaceDeps) {
      const std::string key = DigestBytes(sd.m_UnitKey);
      if (!m_UnitBySkey.contains(key)) {
        continue;
      }
      const auto it = m_CurrentSurfaceStates.find(key);
      if (it != m_CurrentSurfaceStates.end() &&
          (sd.m_ReplaceBit != it->second.second ||
           SplitSurfaceChangedMask(sd.m_Surface, it->second.first) != 0)) {
        return true;
      }
    }
    return false;
  };
  if (const auto found = m_ByPredict.find(DigestBytes(m_Predict[index]));
      found != m_ByPredict.end()) {
    if (found->second && !found->second->m_SurfaceDeps.empty()) {
      refresh_surface_states(*found->second);
    }
    const auto applied = try_apply(found->second, m_Taken, false);
    if (!applied) {
      return std::unexpected(applied.error());
    }
    if (*applied) {
      if (found->second && any_upstream_facet_changed(*found->second)) {
        ++m_SplitSurfaceCutoffs;
      }
      return {};
    }
  }
  if (!m_BySource.empty() && index < program.m_Units.size() &&
      program.m_Units[index]->m_Source) {
    if (const auto found = m_BySource.find(
            DigestBytes(SourceKey(*program.m_Units[index]->m_Source)));
        found != m_BySource.end() && found->second &&
        !found->second->m_SurfaceDeps.empty()) {
      refresh_surface_states(*found->second);
      const auto applied = try_apply(found->second, m_Taken, false);
      if (!applied) {
        return std::unexpected(applied.error());
      }
      if (*applied) {
        ++m_SplitSurfaceCutoffs;
        return {};
      }
      if (last_surface_miss) {
        ++m_SplitSurfaceInvalidations;
      }
    }
  }
  if (is_std && !m_StdContext.empty() && !m_StdByPredict.empty()) {
    if (const auto found = m_StdByPredict.find(DigestBytes(m_StdPredict[index]));
        found != m_StdByPredict.end()) {
      if (found->second && !found->second->m_SurfaceDeps.empty()) {
        refresh_surface_states(*found->second);
      }
      const auto applied = try_apply(found->second, m_StdTaken, true);
      if (!applied) {
        return std::unexpected(applied.error());
      }
    }
  }
  return {};
}

std::expected<void, SummaryStale> VerifyPostBorrowSurfaces(
    const Program& program) {
  auto* summaries = program.m_BodySummaries;
  if (!summaries || summaries->m_SkippedUnits == 0) {
    return {};
  }
  for (size_t u = 0; u < program.m_Units.size(); ++u) {
    RefreshUnitSurfaceState(*summaries, program, u);
  }
  std::vector<const Unit*> skipped_units;
  for (size_t u = 0; u < program.m_Units.size(); ++u) {
    if (!summaries->Skips(u)) {
      continue;
    }
    skipped_units.push_back(program.m_Units[u].get());
    const auto* used = summaries->m_Used[u];
    if (used && !used->m_SurfaceDeps.empty() &&
        !SurfaceDepsSatisfied(*used, summaries->m_CurrentSurfaceStates)) {
      return std::unexpected(SummaryStale{});
    }
  }
  auto has_skipped_peer = [&](const Unit& unit) {
    return std::ranges::any_of(skipped_units, [&](const Unit* skipped) {
      return skipped && SamePackage(*skipped, unit);
    });
  };
  // Index loaded summaries by their path-stable `unit_self_ctx_key` stored in
  // `surface_deps` so adding, deleting, or reordering functions never hides an
  // inferred view change.
  std::unordered_map<std::string, const UnitSummary*> loaded_by_self_key;
  for (const auto& prev_u : summaries->m_Loaded.m_Units) {
    for (const auto& sd : prev_u.m_SurfaceDeps) {
      loaded_by_self_key.try_emplace(DigestBytes(sd.m_UnitKey), &prev_u);
    }
  }
  for (size_t u = 0; u < program.m_Units.size(); ++u) {
    if (summaries->Skips(u) || !program.m_Units[u] ||
        program.m_Units[u]->m_ShippedStd || program.m_Units[u]->m_SnapshotHydrated ||
        !program.m_Units[u]->m_Source || !has_skipped_peer(*program.m_Units[u])) {
      continue;
    }
    const auto& unit = *program.m_Units[u];
    const Digest self_key = UnitSelfCtxKey(summaries->m_Secret, unit);
    const auto prev_it = loaded_by_self_key.find(DigestBytes(self_key));
    if (prev_it == loaded_by_self_key.end() || !prev_it->second) {
      auto has_receiver_method = [](const Function& f) {
        return f.m_Receiver || f.m_InferredReceiverView.m_Active ||
               (!f.m_Parameters.empty() && f.m_Parameters[0].m_Name == "self");
      };
      for (const auto& f : unit.m_Module.m_Functions) {
        if (has_receiver_method(f)) {
          return std::unexpected(SummaryStale{});
        }
      }
      for (const auto& fp : unit.m_Module.m_SynthesizedMethods) {
        if (fp && has_receiver_method(*fp)) {
          return std::unexpected(SummaryStale{});
        }
      }
      continue;
    }
    const auto& prev_u = *prev_it->second;
    auto make_key = [](bool synth, std::string_view link_name) {
      std::string k;
      k.reserve(link_name.size() + 2);
      k.push_back(synth ? '1' : '0');
      k.push_back(':');
      k.append(link_name);
      return k;
    };
    std::unordered_map<std::string, ReceiverView> prev_map;
    for (const auto& iv : prev_u.m_InferredViews) {
      if (!iv.m_LinkName.empty()) {
        prev_map.emplace(make_key(iv.m_IsSynthesized, iv.m_LinkName), iv.m_View);
      }
    }
    std::unordered_set<std::string> matched_prev;
    const ReceiverView empty_rv{};
    for (const auto& f : unit.m_Module.m_Functions) {
      const std::string k = make_key(false, f.m_LinkName);
      const auto it = prev_map.find(k);
      if (it != prev_map.end()) {
        matched_prev.insert(k);
      }
      const ReceiverView& old_rv =
          (it != prev_map.end()) ? it->second : empty_rv;
      if (!ReceiverViewsEqualEntries(f.m_InferredReceiverView, old_rv)) {
        return std::unexpected(SummaryStale{});
      }
    }
    for (const auto& fp : unit.m_Module.m_SynthesizedMethods) {
      if (!fp) {
        continue;
      }
      const std::string k = make_key(true, fp->m_LinkName);
      const auto it = prev_map.find(k);
      if (it != prev_map.end()) {
        matched_prev.insert(k);
      }
      const ReceiverView& old_rv =
          (it != prev_map.end()) ? it->second : empty_rv;
      if (!ReceiverViewsEqualEntries(fp->m_InferredReceiverView, old_rv)) {
        return std::unexpected(SummaryStale{});
      }
    }
    if (matched_prev.size() != prev_map.size()) {
      return std::unexpected(SummaryStale{});
    }
  }
  return {};
}

SummaryCopies CollectSummaryCopies(
    const Program& program, const Partition& cgus,
    const std::vector<std::optional<std::vector<std::string>>>& callees) {
  SummaryCopies copies;
  copies.deps.resize(program.m_Units.size());
  if (!cgus.m_CrossUnitInline) {
    return copies;
  }
  for (size_t i = 0; i < callees.size() && i < cgus.m_Cgus.size(); ++i) {
    if (!callees[i]) {
      continue;
    }
    const size_t unit = cgus.m_Cgus[i].m_Unit;
    for (const auto& entry : *callees[i]) {
      const auto [name, loop_hot] = DecodeCrossUnitCallee(entry);
      const auto found = cgus.m_Functions.find(name);
      if (found == cgus.m_Functions.end()) {
        continue;
      }
      const auto from = CopiedFrom(cgus, *found->second, loop_hot, 0);
      if (!from || *from == unit || *from >= copies.deps.size()) {
        continue;
      }
      copies.copied.push_back(found->second);
      if (unit < copies.deps.size()) {
        copies.deps[unit].push_back(*from);
      }
    }
  }
  for (auto& deps : copies.deps) {
    std::sort(deps.begin(), deps.end());
    deps.erase(std::unique(deps.begin(), deps.end()), deps.end());
  }
  std::sort(copies.copied.begin(), copies.copied.end(), std::less<>{});
  copies.copied.erase(std::unique(copies.copied.begin(), copies.copied.end()),
                      copies.copied.end());
  return copies;
}

bool SummaryCopies::Has(const Function* f) const {
  return std::binary_search(copied.begin(), copied.end(), f, std::less<>{});
}

SummaryFile CollectSummaries(const Program& program,
                             const std::vector<std::string>& inputs,
                             const SummaryCopies* copies) {
  SummaryFile file;
  auto* summaries = program.m_BodySummaries;
  if (!summaries || inputs.size() != program.m_Units.size()) {
    return file;
  }
  std::unordered_map<std::string, size_t> s_to_idx;
  std::unordered_map<std::string, bool> seen, seen_source;
  for (size_t index = 0; index < program.m_Units.size(); ++index) {
    auto* observed =
        summaries->m_Trace ? &summaries->m_Observations[index] : nullptr;
    const auto reject = [&](std::string_view reason) {
      if (observed) {
        observed->m_Collection = reason;
      }
    };
    if (program.m_Units[index]->m_SnapshotHydrated) {
      reject("snapshot");
      continue;
    }
    if (summaries->m_Tainted[index]) {
      reject("tainted");
      continue;
    }
    if (inputs[index].size() != k_HashSize) {
      reject("invalid_input");
      continue;
    }
    if (!seen.emplace(DigestBytes(summaries->m_Predict[index]), true).second) {
      reject("duplicate_prediction");
      continue;
    }
    UnitSummary unit;
    unit.m_Predict = summaries->m_Predict[index];
    std::copy(inputs[index].begin(), inputs[index].end(), unit.m_Input.begin());
    unit.m_Source = summaries->SourceKey(*program.m_Units[index]->m_Source);
    if (!seen_source.emplace(DigestBytes(unit.m_Source), true).second) {
      reject("duplicate_source");
      continue;
    }
    const auto& functions = program.m_Units[index]->m_Module.m_Functions;
    if (functions.size() > kSummaryFunctionLimit ||
        file.m_Units.size() >= kSummaryUnitLimit) {
      reject("limit");
      continue;
    }
    bool fits = true;
    for (size_t i = 0; i < functions.size(); ++i) {
      const auto& f = functions[i];
      if (const auto reason = SummaryExclusion(f); !reason.empty()) {
        if (observed) {
          ++observed->m_Excluded[reason];
        }
        continue;
      }
      // a4b: another CGU lowered a copy of this body; the next build checks it
      // again.
      if (copies && copies->Has(&f)) {
        if (observed) {
          ++observed->m_Excluded["copied"];
        }
        continue;
      }
      // A record the parser would refuse would refuse the whole file: leave the
      // unit out.
      if (f.m_Parameters.size() > kSummaryParameterLimit ||
          f.m_LinkName.size() > kSummaryNameLimit ||
          f.m_LinkName.find('\n') != std::string::npos) {
        fits = false;
        reject("limit");
        break;
      }
      SummaryFunction function;
      function.m_Index = static_cast<uint32_t>(i);
      function.m_Name = f.m_LinkName;
      if (std::find(f.m_ReplacesParameters.begin(), f.m_ReplacesParameters.end(),
                    true) != f.m_ReplacesParameters.end()) {
        function.m_Replaces = f.m_ReplacesParameters;
      }
      // Slice 2: a body still lazy keeps its span; a parsed one records its
      // span when it parses alone exactly as in the file
      // (Function::body_portable).
      Span body{};
      if (f.m_LazyBody.m_End != 0) {
        body = f.m_LazyBody;
      } else if (f.m_BodyPortable && f.m_Body) {
        body = f.m_Body->m_Span;
      }
      if (body.m_Start < body.m_End && body.m_End <= kSummaryOffsetLimit) {
        function.m_BodyStart = static_cast<uint32_t>(body.m_Start);
        function.m_BodyEnd = static_cast<uint32_t>(body.m_End);
      }
      unit.m_Functions.push_back(std::move(function));
    }
    if (copies && index < copies->deps.size()) {
      for (const size_t dep : copies->deps[index]) {
        if (dep < summaries->m_Predict.size()) {
          unit.m_Deps.push_back(summaries->m_Predict[dep]);
        }
      }
      std::sort(unit.m_Deps.begin(), unit.m_Deps.end());
      unit.m_Deps.erase(std::unique(unit.m_Deps.begin(), unit.m_Deps.end()),
                      unit.m_Deps.end());
    }
    if (index < summaries->m_Recorded.size()) {
      const auto& fx = summaries->m_Recorded[index];
      if (fx.size() > k_SummaryEffectLimit ||
          !std::all_of(fx.begin(), fx.end(), ValidateRecordedEffect)) {
        fits = false;
        reject("limit");
      } else {
        unit.m_Effects = fx;
      }
    }
    if (fits) {
      if (summaries->Skips(index) &&
          index < summaries->m_RecordedSurfaceDeps.size() &&
          !summaries->m_RecordedSurfaceDeps[index].empty()) {
        unit.m_SurfaceDeps = summaries->m_RecordedSurfaceDeps[index];
        // Refresh upstream split surfaces/replace_bits in case non-skipped
        // upstream had non-invalidating edits (e.g. non-inline fn body edit).
        if (s_to_idx.empty()) {
          s_to_idx.reserve(program.m_Units.size());
          for (size_t u = 0; u < program.m_Units.size(); ++u) {
            s_to_idx.emplace(DigestBytes(UnitSurfaceKey(program, u)), u);
          }
        }
        const Digest self_key =
            UnitSelfCtxKey(summaries->m_Secret, *program.m_Units[index]);
        for (auto& sd : unit.m_SurfaceDeps) {
          if (DigestEqual(sd.m_UnitKey, self_key)) {
            sd.m_Surface = {UnitSelfInputsVal(program, index), {}, {}, {}};
          } else if (const auto it = s_to_idx.find(DigestBytes(sd.m_UnitKey));
                     it != s_to_idx.end()) {
            const auto split_res = UnitSplitSurfaceHash(program, it->second);
            if (!split_res) {
              std::fprintf(stderr, "internal error: %s\n",
                           split_res.error().c_str());
              std::fflush(stderr);
              std::abort();
            }
            sd.m_Surface = *split_res;
            sd.m_ReplaceBit = UnitHasReplaceBit(program, it->second);
          }
        }
      } else if (!program.m_Units[index]->m_ShippedStd) {
        if (index < program.m_ConsumedSurfaces.size()) {
          unit.m_SurfaceDeps.reserve(program.m_ConsumedSurfaces[index].size() +
                                    1);
          for (const auto& [imp, mask] : program.m_ConsumedSurfaces[index]) {
            if (imp == index || imp >= program.m_Units.size() ||
                !ValidSurfaceMask(mask)) {
              continue;
            }
            SurfaceDependency sd;
            sd.m_UnitKey = UnitSurfaceKey(program, imp);
            sd.m_ConsumedMask = mask;
            sd.m_ReplaceBit = UnitHasReplaceBit(program, imp);
            const auto split_res = UnitSplitSurfaceHash(program, imp);
            if (!split_res) {
              std::fprintf(stderr, "internal error: %s\n",
                           split_res.error().c_str());
              std::fflush(stderr);
              std::abort();
            }
            sd.m_Surface = *split_res;
            if (!DigestEqual(sd.m_UnitKey, unit.m_Predict)) {
              unit.m_SurfaceDeps.push_back(sd);
            }
          }
        }
        SurfaceDependency self_sd;
        self_sd.m_UnitKey =
            UnitSelfCtxKey(summaries->m_Secret, *program.m_Units[index]);
        self_sd.m_ConsumedMask = SurfaceFacetMask(SurfaceFacet::Decl);
        self_sd.m_ReplaceBit = false;
        self_sd.m_Surface = {UnitSelfInputsVal(program, index), {}, {}, {}};
        if (!DigestEqual(self_sd.m_UnitKey, unit.m_Predict)) {
          unit.m_SurfaceDeps.push_back(self_sd);
        }
        std::sort(unit.m_SurfaceDeps.begin(), unit.m_SurfaceDeps.end(),
                  [](const SurfaceDependency& a, const SurfaceDependency& b) {
                    return a.m_UnitKey < b.m_UnitKey;
                  });
      }
      if (unit.m_SurfaceDeps.size() > kSummaryUnitLimit) {
        fits = false;
        reject("limit");
      }
    }
    if (fits) {
      unit.m_InferredViews = CollectUnitInferredViews(*program.m_Units[index]);
      file.m_Units.push_back(std::move(unit));
    }
  }
  return file;
}
}  // namespace Agni
