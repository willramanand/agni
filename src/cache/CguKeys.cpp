#include "cache/CguKeys.hpp"
#include "cache/CguKeysInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/concurrency/WorkerPool.hpp"
#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "cache/RecordFields.hpp"
#include "cache/SurfaceDependencies.hpp"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Interface.hpp"
#include "model/Program.hpp"
#include "model/SurfaceHash.hpp"
#include "model/Unit.hpp"
#include "partition/CrossUnit.hpp"
#include "partition/Partition.hpp"
#include "work_counts.hpp"

namespace Agni {

using cache_internal::AppendImportedSurfaces;
using cache_internal::CollectBodyCallsStmt;
using cache_internal::HashField;
using cache_internal::LayoutText;

std::string UnitInputDigest(const Program& program, size_t index,
                            uint64_t* source_bytes_hashed) {
  const auto& unit = *program.m_Units.at(index);
  const auto& text = unit.m_Source->m_Text;
  if (source_bytes_hashed) {
    *source_bytes_hashed += text.size();
  }
  Hasher hasher;
  hasher.Update("crux-cgu-unit-4\n");  // 4: import surfaces (P2 b5), 3: R5.3d
  HashField(hasher, unit.m_Source->m_Path);
  HashField(hasher, unit.m_PackageId);
  HashField(hasher, unit.m_RuntimePath);
  HashField(hasher, unit.m_Module.m_Name);
  HashField(hasher, HashBytes(text));
  // L4 (D642): each embedded file's path and bytes, so an edit rebuilds the
  // unit. Only units that embed add fields, so every other key stays as before.
  if (!unit.m_Embedded.empty()) {
    HashField(hasher, "embeds=" + std::to_string(unit.m_Embedded.size()));
    for (const auto& file : unit.m_Embedded) {
      if (source_bytes_hashed) {
        *source_bytes_hashed += file.m_Bytes.size();
      }
      HashField(hasher, file.m_Path);
      HashField(hasher, HashBytes(file.m_Bytes));
    }
  }
  // H5.3a slice 2 (D-H5.8): the build evaluations its selection read, so a
  // profile / feature toggle misses exactly the units whose selection it can
  // change.
  if (!unit.m_Module.m_ConditionInputs.empty()) {
    HashField(hasher, "conditions=" +
                          std::to_string(unit.m_Module.m_ConditionInputs.size()));
    for (const auto& input : unit.m_Module.m_ConditionInputs) {
      HashField(hasher, input);
    }
  }
  // R5.3d: what each symbol import resolves to (a facade rebinding changes it
  // while the importer's text and every imported interface stay the same).
  const auto identities_res = ImportedSymbolIdentities(program, index, false);
  if (!identities_res) {
    std::fprintf(stderr, "internal error: %s\n",
                 identities_res.error().c_str());
    std::fflush(stderr);
    std::abort();
  }
  HashField(hasher, *identities_res);
  AppendImportedSurfaces(hasher, program, index);
  const auto digest = hasher.GetDigest();
  return {reinterpret_cast<const char*>(digest.data()), digest.size()};
}

UnitInputs::UnitInputs(const Program& program, uint64_t* source_bytes_hashed,
                       const std::vector<std::string>* precomputed)
    : program_(program),
      source_bytes_hashed_(source_bytes_hashed),
      precomputed_(precomputed),
      inputs_(program.m_Units.size()) {}
const std::string& UnitInputs::operator()(size_t unit) {
  auto& slot = inputs_.at(unit);
  if (!slot) {
    if (precomputed_ && unit < precomputed_->size()) {
      slot.emplace((*precomputed_)[unit]);
    } else {
      slot.emplace(UnitInputDigest(program_, unit, source_bytes_hashed_));
    }
  }
  return *slot;
}

std::vector<std::string> UnitInputDigests(const Program& program,
                                         size_t workers,
                                         uint64_t* source_bytes_hashed) {
  const size_t count = program.m_Units.size();
  // Phase 5B: compute per-unit interface_text + fingerprint + prefix hash in
  // parallel, then fold surface hashes in the exact serial post-order before
  // concurrent unit_input_digest reads.
  if (const auto precomputed = PrecomputeInterfaceSurfaces(program, workers);
      !precomputed) {
    std::fprintf(stderr, "internal error: %s\n", precomputed.error().c_str());
    std::fflush(stderr);
    std::abort();
  }
  std::vector<std::string> digests(count);
  std::vector<uint64_t> bytes(count, 0);
  RunPool(workers, count, [&](size_t i) {
    digests[i] = UnitInputDigest(program, i, &bytes[i]);
    return true;
  });
  if (source_bytes_hashed) {
    for (const auto b : bytes) {
      *source_bytes_hashed += b;
    }
  }
  return digests;
}

namespace {

// Phase 3A: per-function digest of one generic template (`span` + `body` slice
// + exact start line/col so panic/debug locations match clean builds
// byte-for-byte; falls back to full `unit_input` for synthetic/out-of-range
// spans).
std::string GenericTemplateDigest(const Program& program, size_t unit_index,
                                  const Function& tmpl,
                                  UnitInputs& unit_input) {
  const auto& unit = *program.m_Units.at(unit_index);
  const auto& text = unit.m_Source->m_Text;
  const bool has_span =
      tmpl.m_Span.m_Start < tmpl.m_Span.m_End && tmpl.m_Span.m_End <= text.size();
  const bool has_body = tmpl.m_Body &&
                        tmpl.m_Body->m_Span.m_Start < tmpl.m_Body->m_Span.m_End &&
                        tmpl.m_Body->m_Span.m_End <= text.size();
  Hasher hasher;
  hasher.Update("crux-cgu-generic-tmpl-1\n");
  HashField(hasher, tmpl.m_LinkName);
  if (!has_span || !has_body) {
    HashField(hasher, "full-unit");
    HashField(hasher, unit_input(unit_index));
  } else {
    const auto [fn_line, fn_col] = unit.m_Source->Position(tmpl.m_Span.m_Start);
    const auto [body_line, body_col] =
        unit.m_Source->Position(tmpl.m_Body->m_Span.m_Start);
    HashField(hasher, std::to_string(fn_line) + ':' + std::to_string(fn_col));
    HashField(hasher,
              std::to_string(body_line) + ':' + std::to_string(body_col));
    const size_t slice_start = std::min(tmpl.m_Span.m_Start, tmpl.m_Body->m_Span.m_Start);
    const size_t slice_end = std::max(tmpl.m_Span.m_End, tmpl.m_Body->m_Span.m_End);
    HashField(hasher, std::string_view(text.data() + slice_start,
                                       slice_end - slice_start));
    HashField(hasher, tmpl.m_InlineHint);
    std::string rep;
    rep.reserve(tmpl.m_ReplacesParameters.size());
    for (const bool bit : tmpl.m_ReplacesParameters) {
      rep.push_back(bit ? '1' : '0');
    }
    HashField(hasher, rep);
    for (const auto& tf : tmpl.m_TargetFeatures) {
      HashField(hasher, tf);
    }
  }
  const auto digest = hasher.GetDigest();
  return {reinterpret_cast<const char*>(digest.data()), digest.size()};
}
}  // namespace

std::vector<Digest> CguKeys(const Digest& secret, const CguKeyContext& context,
                            const Program& program, const Partition& cgus,
                            UnitInputs& unit_input) {
  Hasher base(secret);
  // 21: G0.3 A3 copy origin class (std / dep / root thresholds; CGUs keyed by
  // their class). 20: G0.3 A3 C5 optional copies under their own `.copy` symbol
  // (fn addresses name the original definition). 19: G0.3 A2 fair cross-unit
  // copy budget (tiny callees exempt, explicit-inline own pool). 18: Phase 7B
  // canonical pure-`shipped_std` `<std-instances>` shards & finer `-O2` user
  // shards. 17: Phase 5A fast_x64 non-LLVM O0 backend isolation
  // (`backend=fast|llvm`). 16: closure ABI/signature folding in layout_text &
  // unit_provider_context_digest. 15: Phase 3A per-function generic provider
  // digests & bounded O2 cross-unit inline fanout. 14: Phase 2 reachability
  // pruning (key reach=1/0, CGU fns list, and statics flag). 13: split
  // Slice<T>/SliceMut<T> (ptr, i64) param ABI with alias/align attributes. 12:
  // R10 CGU bucketing + opt-level CGU strategies (cross_unit_inline keyed
  // explicitly). 11: entry CGU test/bench table & startup hooks (V-003), 10:
  // user annotations (UA.1), 9: owned instances (P2 b7), 8: O2 CGU strategy (P2
  // a3, on top of b5; a4: copies keyed by copy_key), 7: early cutoff (P2 b5),
  // 5: PF1.a layouts.
  base.Update("crux-cgu-22\n");
  HashField(base, context.build_id);
  HashField(base, context.llvm_identity);
  HashField(base, context.target_json);
  HashField(base, context.triple);
  HashField(base, context.option.substr(1));
  if (context.option != "-O0") {
    // P2 a3: one whole-program CGU, or unit CGUs importing small callee bodies.
    HashField(base, "cgus=" + context.cgus);
  }
  HashField(base, context.trace_resources ? "trace=1" : "trace=0");
  HashField(base, context.emit_llvm ? "emit_llvm=1" : "emit_llvm=0");
  HashField(base, "debug=" + context.debug);
  HashField(base, context.remap);
  if (!context.sanitize.empty()) {
    HashField(base, "sanitize=" + context.sanitize);
  }
  if (!context.unsafe_checks.empty()) {
    HashField(base, "unsafe-checks=" + context.unsafe_checks);
  }
  if (!context.library.empty()) {
    HashField(base, "library=" + context.library);
  }
  if (!context.lto.empty()) {
    HashField(base, "lto=" + context.lto);
  }
  if (!context.backend.empty()) {
    HashField(base, "backend=" + context.backend);
  }
  // P2 b7 (D-P2.49): a CGU calling owned instances declares them instead of
  // holding copies.
  HashField(base,
            cgus.m_InstancesOwned ? "instances=owned" : "instances=copies");
  HashField(base, cgus.m_CrossUnitInline ? "cross_unit=1" : "cross_unit=0");
  HashField(base, cgus.m_ReachabilityPruned ? "reach=1" : "reach=0");
  std::vector<std::optional<std::string>> provider_ctx_memo(
      program.m_Units.size());
  std::unordered_map<const Function*, std::string> generic_tmpl_memo;
  std::unordered_map<std::string, std::pair<Digest, uint64_t>>
      layout_digest_memo;
  auto hash_layout_types = [&](Hasher& hasher,
                               const std::vector<std::string>& types) {
    if (types.empty()) {
      return;
    }
    std::string key;
    for (const auto& t : types) {
      key += std::to_string(t.size());
      key.push_back(':');
      key += t;
    }
    auto it = layout_digest_memo.find(key);
    if (it == layout_digest_memo.end()) {
      const auto layouts = LayoutText(program, types);
      it = layout_digest_memo
               .emplace(std::move(key),
                        std::pair{HashBytes(layouts), layouts.size()})
               .first;
    }
    if (auto* counter = unit_input.BytesHashed()) {
      *counter += it->second.second;
    }
    HashField(hasher, "layouts");
    HashField(hasher, it->second.first);
  };
  auto cached_generic_template_digest =
      [&](size_t u, const Function& tmpl) -> const std::string& {
    auto it = generic_tmpl_memo.find(&tmpl);
    if (it == generic_tmpl_memo.end()) {
      it = generic_tmpl_memo
               .emplace(&tmpl,
                        GenericTemplateDigest(program, u, tmpl, unit_input))
               .first;
    }
    return it->second;
  };
  auto provider_ctx = [&](size_t u) -> const std::string& {
    auto& slot = provider_ctx_memo.at(u);
    if (!slot) {
      slot.emplace(UnitProviderContextDigest(program, u));
    }
    return *slot;
  };
  std::vector<Digest> keys;
  keys.reserve(cgus.m_Cgus.size());
  for (const auto& cgu : cgus.m_Cgus) {
    Hasher hasher = base;
    if (cgu.m_WholeProgram) {
      HashField(hasher, "whole_program");
      HashField(hasher, std::to_string(program.m_Order.size()));
      for (auto index : program.m_Order) {
        HashField(hasher, unit_input(index));
      }
      HashField(hasher, cgu.m_Statics ? "statics=1" : "statics=0");
      HashField(hasher, "fns=" + std::to_string(cgu.m_Fns.size()));
      for (const auto& f : cgu.m_Fns) {
        HashField(hasher, f.m_Function->m_LinkName);
      }
    } else {
      auto canonical_unit_less = [&](size_t a, size_t b) {
        const auto& ua = *program.m_Units[a];
        const auto& ub = *program.m_Units[b];
        if (ua.m_Module.m_Name != ub.m_Module.m_Name) {
          return ua.m_Module.m_Name < ub.m_Module.m_Name;
        }
        if (ua.m_PackageId != ub.m_PackageId) {
          return ua.m_PackageId < ub.m_PackageId;
        }
        return ua.m_Source->m_Path < ub.m_Source->m_Path;
      };
      auto canonical_generic_less =
          [&](const std::pair<size_t, const Function*>& a,
              const std::pair<size_t, const Function*>& b) {
            if (a.first != b.first) {
              return canonical_unit_less(a.first, b.first);
            }
            return a.second->m_LinkName < b.second->m_LinkName;
          };
      if (cgu.m_Instances) {
        // Phase 3A / 7B: an instance shard depends on its provider units'
        // declarations / non-plain-body context and the exact generic templates
        // it instantiates, not on unrelated plain function bodies in those
        // provider units. Sort provider contexts and generic templates by
        // canonical
        // `(module.name, package_id, source->path[, link_name])` rather than
        // per-program unit indices so `AGNI_STD_CACHE` keys are 100%
        // independent of import order.
        HashField(hasher,
                  cgu.m_StdInstances ? "std_instance_shard" : "instance_shard");
        if (cgus.m_CrossUnitInline && !cgu.m_StdInstances &&
            !program.m_Units.empty()) {
          // G0.3 A3: instances may call into any package; which one is the root
          // decides their callees' copy class. A pure-std shard only calls std.
          HashField(hasher, "root=" + program.m_Units[0]->m_PackageId);
        }
        HashField(hasher, "instances=" + std::to_string(cgu.m_Fns.size()));
        for (const auto& f : cgu.m_Fns) {
          HashField(hasher, f.m_Function->m_LinkName);
        }
        std::vector<size_t> ctx_units = cgu.m_Providers;
        ctx_units.push_back(cgu.m_Unit);
        std::sort(ctx_units.begin(), ctx_units.end());
        ctx_units.erase(std::unique(ctx_units.begin(), ctx_units.end()),
                        ctx_units.end());
        std::sort(ctx_units.begin(), ctx_units.end(), canonical_unit_less);
        HashField(hasher, "provider-ctxs=" + std::to_string(ctx_units.size()));
        for (const auto index : ctx_units) {
          HashField(hasher, provider_ctx(index));
        }
        auto tmpls = cgu.m_GenericProviders;
        std::sort(tmpls.begin(), tmpls.end(), canonical_generic_less);
        HashField(hasher, "generic-templates=" + std::to_string(tmpls.size()));
        for (const auto& [u, tmpl] : tmpls) {
          HashField(hasher, cached_generic_template_digest(u, *tmpl));
        }
      } else {
        HashField(hasher, "unit");
        HashField(hasher, unit_input(cgu.m_Unit));
        if (cgus.m_CrossUnitInline && cgu.m_Unit < cgus.m_UnitOrigins.size()) {
          // G0.3 A3: copy thresholds hang on the callee's origin class. A unit
          // calls only its own package and its dependencies, so its own class
          // fixes the class of every callee (a dependency object serves any
          // root but itself).
          static constexpr const char* kOrigins[] = {"origin=std", "origin=dep",
                                                     "origin=root"};
          HashField(hasher,
                    kOrigins[static_cast<size_t>(cgus.m_UnitOrigins[cgu.m_Unit])]);
        }
        HashField(hasher, cgu.m_Statics ? "statics=1" : "statics=0");
        HashField(hasher, "fns=" + std::to_string(cgu.m_Fns.size()));
        for (const auto& f : cgu.m_Fns) {
          HashField(hasher, f.m_Function->m_LinkName);
        }
        auto providers = cgu.m_Providers;
        std::sort(providers.begin(), providers.end(), canonical_unit_less);
        HashField(hasher, "providers=" + std::to_string(providers.size()));
        for (const auto index : providers) {
          HashField(hasher, provider_ctx(index));
        }
        auto tmpls = cgu.m_GenericProviders;
        std::sort(tmpls.begin(), tmpls.end(), canonical_generic_less);
        HashField(hasher, "generic-templates=" + std::to_string(tmpls.size()));
        for (const auto& [u, tmpl] : tmpls) {
          HashField(hasher, cached_generic_template_digest(u, *tmpl));
        }
      }
      // PF1.a (P-008): the transitive layout of the instances' type arguments.
      hash_layout_types(hasher, cgu.m_LayoutTypes);
      if (cgu.m_Entry && !program.m_Units.empty()) {
        if (context.test_build || context.bench_build) {
          const auto& root = *program.m_Units[0];
          HashField(hasher,
                    context.bench_build ? "entry-benches" : "entry-tests");
          for (const auto& unit : program.m_Units) {
            if (unit->m_ShippedStd || unit->m_PackageId != root.m_PackageId) {
              continue;
            }
            for (const auto& f : unit->m_Module.m_Functions) {
              if (context.test_build && f.m_Test) {
                HashField(hasher, "t");
                HashField(hasher, unit->m_Module.m_Name);
                HashField(hasher, f.m_LinkName);
                HashField(hasher, f.m_TestPanics);
                HashField(hasher, f.m_TestName);
                HashField(hasher, f.m_TestSerial ? "1" : "0");
                for (const auto& tag : f.m_TestTags) {
                  HashField(hasher, "tag");
                  HashField(hasher, tag);
                }
              } else if ((context.test_build || context.bench_build) &&
                         f.m_Bench) {
                HashField(hasher, "b");
                HashField(hasher, unit->m_Module.m_Name);
                HashField(hasher, f.m_LinkName);
                HashField(hasher, f.m_TestName);
              }
            }
          }
        } else if (context.library.empty()) {
          const bool posix = program.m_Target &&
                             std::string_view{program.m_Target->os} != "windows";
          bool args = false, ignore_sigpipe = false, main_thread = false,
               executable = false;
          for (const auto& unit : program.m_Units) {
            if (!unit->m_ShippedStd) {
              continue;
            }
            for (const auto& f : unit->m_Module.m_Functions) {
              for (const auto& a : f.m_Annotations) {
                if (a.m_Space != "runtime" || a.m_Name != "hook" || !a.m_Text) {
                  continue;
                }
                if (*a.m_Text == "args") {
                  args = args || posix;
                } else if (*a.m_Text == "ignore_sigpipe") {
                  ignore_sigpipe = ignore_sigpipe || posix;
                } else if (*a.m_Text == "main_thread") {
                  main_thread = true;
                } else if (*a.m_Text == "executable") {
                  executable = true;
                }
              }
            }
          }
          std::string panic_hook;
          bool panic_hook_external = false;
          for (const auto& unit : program.m_Units) {
            for (const auto& f : unit->m_Module.m_Functions) {
              if (f.m_PanicHook) {
                panic_hook = f.m_LinkName;
                panic_hook_external = std::none_of(
                    cgu.m_Fns.begin(), cgu.m_Fns.end(),
                    [&](const auto& entry) { return entry.m_Function == &f; });
                break;
              }
            }
            if (!panic_hook.empty()) {
              break;
            }
          }
          HashField(hasher, "entry-hooks");
          HashField(hasher, std::string(1, args ? '1' : '0') +
                                (ignore_sigpipe ? '1' : '0') +
                                (main_thread ? '1' : '0') +
                                (executable ? '1' : '0') +
                                (panic_hook_external ? '1' : '0'));
          HashField(hasher, panic_hook);
        }
      }
    }
    HashField(hasher, cgu.m_Entry ? "entry=1" : "entry=0");
    if (cgu.m_StdInstances) {
      // Canonical pure-`shipped_std` shard key is independent of
      // project-specific shard ordinal / total shard count so unrelated
      // projects hit `AGNI_STD_CACHE`.
      HashField(hasher, "std_bucket=canonical");
    } else {
      HashField(hasher,
                std::to_string(cgu.m_Bucket) + '/' + std::to_string(cgu.m_Buckets));
    }
    keys.push_back(hasher.GetDigest());
    if (active_work) {
      // A mixed instance shard belongs to the project, even if its first
      // template happens to be std. A whole-program key belongs to the entry
      // module.
      const bool standard = cgu.m_Instances
                                ? cgu.m_StdInstances
                                : program.m_Units[cgu.m_Unit]->m_ShippedStd;
      ++active_work->for_unit(standard).m_PartitionKeysRecomputed;
    }
  }
  return keys;
}

namespace {
// G0.3 A5: per-callee closure digest so editing an unrelated uncopied function
// in the provider unit keeps caller CGUs cached while preserving byte-identical
// codegen and panic/debug lines.
std::string CopiedFunctionDigest(
    const Program& program, const Partition& cgus, size_t unit_idx,
    const Function& root, UnitInputs& inputs,
    std::unordered_map<size_t, std::string>& provider_ctx_memo) {
  auto& ctx = provider_ctx_memo[unit_idx];
  if (ctx.empty()) {
    ctx = UnitProviderContextDigest(program, unit_idx);
  }
  const auto& unit = *program.m_Units.at(unit_idx);
  const auto& text = unit.m_Source->m_Text;
  Hasher hasher;
  hasher.Update("crux-cgu-copied-fn-1\n");
  HashField(hasher, ctx);

  std::vector<const Function*> worklist{&root};
  std::unordered_set<const Function*> visited{&root};
  const size_t buckets =
      unit_idx < cgus.m_UnitBuckets.size() ? cgus.m_UnitBuckets[unit_idx] : 1;
  for (size_t wi = 0; wi < worklist.size(); ++wi) {
    const Function& cur = *worklist[wi];
    HashField(hasher, cur.m_LinkName);
    const bool has_span =
        cur.m_Span.m_Start < cur.m_Span.m_End && cur.m_Span.m_End <= text.size();
    const bool has_body = cur.m_Body &&
                          cur.m_Body->m_Span.m_Start < cur.m_Body->m_Span.m_End &&
                          cur.m_Body->m_Span.m_End <= text.size();
    if (!has_span || !has_body) {
      HashField(hasher, "full-unit");
      HashField(hasher, inputs(unit_idx));
    } else {
      const auto [fn_line, fn_col] = unit.m_Source->Position(cur.m_Span.m_Start);
      const auto [body_line, body_col] =
          unit.m_Source->Position(cur.m_Body->m_Span.m_Start);
      HashField(hasher, std::to_string(fn_line) + ':' + std::to_string(fn_col));
      HashField(hasher,
                std::to_string(body_line) + ':' + std::to_string(body_col));
      const size_t slice_start = std::min(cur.m_Span.m_Start, cur.m_Body->m_Span.m_Start);
      const size_t slice_end = std::max(cur.m_Span.m_End, cur.m_Body->m_Span.m_End);
      const std::string_view slice(text.data() + slice_start,
                                   slice_end - slice_start);
      if (auto* counter = inputs.BytesHashed()) {
        *counter += slice.size();
      }
      HashField(hasher, slice);
      HashField(hasher, cur.m_InlineHint);
      std::string rep;
      rep.reserve(cur.m_ReplacesParameters.size());
      for (const bool bit : cur.m_ReplacesParameters) {
        rep.push_back(bit ? '1' : '0');
      }
      HashField(hasher, rep);
      for (const auto& tf : cur.m_TargetFeatures) {
        HashField(hasher, tf);
      }
    }
    if (cur.m_Body) {
      std::vector<std::string_view> called;
      CollectBodyCallsStmt(*cur.m_Body, called);
      for (const auto callee_name : called) {
        const auto it = cgus.m_Functions.find(callee_name);
        if (it == cgus.m_Functions.end() || !it->second) {
          continue;
        }
        const Function* next = it->second;
        const auto nu = cgus.m_FunctionUnits.find(next);
        if (nu != cgus.m_FunctionUnits.end() && nu->second == unit_idx &&
            !CguVisible(cgus, *next, buckets) && visited.insert(next).second) {
          worklist.push_back(next);
        }
      }
    }
    if (cur.m_DefaultTemplate) {
      const auto nu = cgus.m_FunctionUnits.find(cur.m_DefaultTemplate);
      if (nu != cgus.m_FunctionUnits.end() && nu->second == unit_idx &&
          visited.insert(cur.m_DefaultTemplate).second) {
        worklist.push_back(cur.m_DefaultTemplate);
      }
    }
  }
  const auto digest = hasher.GetDigest();
  return {reinterpret_cast<const char*>(digest.data()), digest.size()};
}
}  // namespace

Digest CopyKey(const Digest& secret, const Digest& base, const Program& program,
               const Partition& cgus, const std::vector<std::string>& callees,
               UnitInputs& inputs, size_t cgu_unit) {
  Hasher hasher(secret);
  hasher.Update("crux-cgu-copy-3\n");
  HashField(hasher, base);
  HashField(hasher, std::to_string(callees.size()));
  std::unordered_map<size_t, std::string> provider_ctx_memo;
  for (const auto& entry_name : callees) {
    HashField(hasher, entry_name);
    const auto [name, loop_hot] = DecodeCrossUnitCallee(entry_name);
    const auto found = cgus.m_Functions.find(name);
    const auto unit = found == cgus.m_Functions.end()
                          ? cgus.m_FunctionUnits.end()
                          : cgus.m_FunctionUnits.find(found->second);
    if (unit == cgus.m_FunctionUnits.end()) {
      HashField(
          hasher,
          "unknown");  // the program no longer has it: never a recorded answer
      continue;
    }
    const Function& f = *found->second;
    const auto from = CopiedFrom(cgus, f, loop_hot, 0);
    if (!from) {
      // A call to the external symbol: only its signature (and the callee's
      // flags the call reads) is lowered here, masked by the consumer's split
      // surface facets when known.
      HashField(hasher, "call");
      if (cgu_unit < program.m_Units.size() && program.m_Units[cgu_unit] &&
          !program.m_Units[cgu_unit]->m_ShippedStd &&
          cgu_unit < program.m_ConsumedSurfaces.size() &&
          !program.m_ConsumedSurfaces[cgu_unit].empty()) {
        const auto mit = program.m_ConsumedSurfaces[cgu_unit].find(unit->second);
        const uint8_t mask =
            (mit != program.m_ConsumedSurfaces[cgu_unit].end() &&
             ValidSurfaceMask(mit->second))
                ? mit->second
                : SurfaceFacetMask(SurfaceFacet::Decl);
        const auto split_res = UnitSplitSurfaceHash(program, unit->second);
        if (!split_res) {
          std::fprintf(stderr, "internal error: %s\n",
                       split_res.error().c_str());
          std::fflush(stderr);
          std::abort();
        }
        HashField(hasher, ConsumedSurfaceDigest(
                              {}, UnitSurfaceKey(program, unit->second), mask,
                              UnitHasReplaceBit(program, unit->second),
                              *split_res));
      } else {
        const auto hash_res = InterfaceSurfaceHash(program, unit->second);
        if (!hash_res) {
          std::fprintf(stderr, "internal error: %s\n",
                       hash_res.error().c_str());
          std::fflush(stderr);
          std::abort();
        }
        HashField(hasher, hash_res->get());
      }
      continue;
    }
    // G0.3 A5: hash the copied callee's per-fn body closure + provider unit
    // context instead of the entire provider unit's source bytes.
    HashField(hasher, "copy");
    HashField(hasher, CopiedFunctionDigest(program, cgus, *from, f, inputs,
                                           provider_ctx_memo));
    if (f.m_Instance) {
      // PF1.a: the clone's code depends on its type arguments' layouts.
      const auto index = cgus.m_InstanceIndices.find(&f);
      const auto layouts =
          index != cgus.m_InstanceIndices.end() &&
                  index->second < cgus.m_InstanceLayoutTypes.size()
              ? LayoutText(program, cgus.m_InstanceLayoutTypes[index->second])
              : std::string();
      if (auto* counter = inputs.BytesHashed()) {
        *counter += layouts.size();
      }
      HashField(hasher, HashBytes(layouts));
    }
  }
  return hasher.GetDigest();
}

}  // namespace Agni
