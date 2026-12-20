#include "cache/cgu_keys.h"
#include "cache/CguKeysInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <exception>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/concurrency/worker_pool.h"
#include "base/digest.h"
#include "base/hash.h"
#include "cache/record_fields.h"
#include "cache/surface_dependencies.h"
#include "model/annotation.h"
#include "model/ast.h"
#include "model/function.h"
#include "model/interface.h"
#include "model/program.h"
#include "model/surface_hash.h"
#include "model/unit.h"
#include "partition/cross_unit.h"
#include "partition/partition.h"
#include "work_counts.hpp"

namespace crux {

using cache_internal::AppendImportedSurfaces;
using cache_internal::CollectBodyCallsStmt;
using cache_internal::HashField;
using cache_internal::LayoutText;

std::string UnitInputDigest(const Program& program, size_t index,
                            uint64_t* source_bytes_hashed) {
  const auto& unit = *program.units.at(index);
  const auto& text = unit.source->text;
  if (source_bytes_hashed) {
    *source_bytes_hashed += text.size();
  }
  Hasher hasher;
  hasher.Update("crux-cgu-unit-4\n");  // 4: import surfaces (P2 b5), 3: R5.3d
  HashField(hasher, unit.source->path);
  HashField(hasher, unit.package_id);
  HashField(hasher, unit.runtime_path);
  HashField(hasher, unit.module.name);
  HashField(hasher, HashBytes(text));
  // L4 (D642): each embedded file's path and bytes, so an edit rebuilds the
  // unit. Only units that embed add fields, so every other key stays as before.
  if (!unit.embedded.empty()) {
    HashField(hasher, "embeds=" + std::to_string(unit.embedded.size()));
    for (const auto& file : unit.embedded) {
      if (source_bytes_hashed) {
        *source_bytes_hashed += file.bytes.size();
      }
      HashField(hasher, file.path);
      HashField(hasher, HashBytes(file.bytes));
    }
  }
  // H5.3a slice 2 (D-H5.8): the build evaluations its selection read, so a
  // profile / feature toggle misses exactly the units whose selection it can
  // change.
  if (!unit.module.condition_inputs.empty()) {
    HashField(hasher, "conditions=" +
                          std::to_string(unit.module.condition_inputs.size()));
    for (const auto& input : unit.module.condition_inputs) {
      HashField(hasher, input);
    }
  }
  // R5.3d: what each symbol import resolves to (a facade rebinding changes it
  // while the importer's text and every imported interface stay the same).
  const auto identities_res = imported_symbol_identities(program, index, false);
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
      inputs_(program.units.size()) {}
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

std::expected<std::vector<std::string>, std::exception_ptr> UnitInputDigests(
    const Program& program, size_t workers, uint64_t* source_bytes_hashed) {
  const size_t count = program.units.size();
  // Phase 5B: compute per-unit interface_text + fingerprint + prefix hash in
  // parallel, then fold surface hashes in the exact serial post-order before
  // concurrent unit_input_digest reads.
  if (const auto precomputed = precompute_interface_surfaces(program, workers);
      !precomputed) {
    std::fprintf(stderr, "internal error: %s\n", precomputed.error().c_str());
    std::fflush(stderr);
    std::abort();
  }
  std::vector<std::string> digests(count);
  std::vector<uint64_t> bytes(count, 0);
  const auto escaped = RunPool(workers, count, [&](size_t i) {
    digests[i] = UnitInputDigest(program, i, &bytes[i]);
    return true;
  });
  for (const auto& error : escaped) {
    if (error) {
      return std::unexpected(error);
    }
  }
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
  const auto& unit = *program.units.at(unit_index);
  const auto& text = unit.source->text;
  const bool has_span =
      tmpl.span.start < tmpl.span.end && tmpl.span.end <= text.size();
  const bool has_body = tmpl.body &&
                        tmpl.body->span.start < tmpl.body->span.end &&
                        tmpl.body->span.end <= text.size();
  Hasher hasher;
  hasher.Update("crux-cgu-generic-tmpl-1\n");
  HashField(hasher, tmpl.link_name);
  if (!has_span || !has_body) {
    HashField(hasher, "full-unit");
    HashField(hasher, unit_input(unit_index));
  } else {
    const auto [fn_line, fn_col] = unit.source->position(tmpl.span.start);
    const auto [body_line, body_col] =
        unit.source->position(tmpl.body->span.start);
    HashField(hasher, std::to_string(fn_line) + ':' + std::to_string(fn_col));
    HashField(hasher,
              std::to_string(body_line) + ':' + std::to_string(body_col));
    const size_t slice_start = std::min(tmpl.span.start, tmpl.body->span.start);
    const size_t slice_end = std::max(tmpl.span.end, tmpl.body->span.end);
    HashField(hasher, std::string_view(text.data() + slice_start,
                                       slice_end - slice_start));
    HashField(hasher, tmpl.inline_hint);
    std::string rep;
    rep.reserve(tmpl.replaces_parameters.size());
    for (const bool bit : tmpl.replaces_parameters) {
      rep.push_back(bit ? '1' : '0');
    }
    HashField(hasher, rep);
    for (const auto& tf : tmpl.target_features) {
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
            cgus.instances_owned ? "instances=owned" : "instances=copies");
  HashField(base, cgus.cross_unit_inline ? "cross_unit=1" : "cross_unit=0");
  HashField(base, cgus.reachability_pruned ? "reach=1" : "reach=0");
  std::vector<std::optional<std::string>> provider_ctx_memo(
      program.units.size());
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
  keys.reserve(cgus.cgus.size());
  for (const auto& cgu : cgus.cgus) {
    Hasher hasher = base;
    if (cgu.whole_program) {
      HashField(hasher, "whole_program");
      HashField(hasher, std::to_string(program.order.size()));
      for (auto index : program.order) {
        HashField(hasher, unit_input(index));
      }
      HashField(hasher, cgu.statics ? "statics=1" : "statics=0");
      HashField(hasher, "fns=" + std::to_string(cgu.fns.size()));
      for (const auto& f : cgu.fns) {
        HashField(hasher, f.function->link_name);
      }
    } else {
      auto canonical_unit_less = [&](size_t a, size_t b) {
        const auto& ua = *program.units[a];
        const auto& ub = *program.units[b];
        if (ua.module.name != ub.module.name) {
          return ua.module.name < ub.module.name;
        }
        if (ua.package_id != ub.package_id) {
          return ua.package_id < ub.package_id;
        }
        return ua.source->path < ub.source->path;
      };
      auto canonical_generic_less =
          [&](const std::pair<size_t, const Function*>& a,
              const std::pair<size_t, const Function*>& b) {
            if (a.first != b.first) {
              return canonical_unit_less(a.first, b.first);
            }
            return a.second->link_name < b.second->link_name;
          };
      if (cgu.instances) {
        // Phase 3A / 7B: an instance shard depends on its provider units'
        // declarations / non-plain-body context and the exact generic templates
        // it instantiates, not on unrelated plain function bodies in those
        // provider units. Sort provider contexts and generic templates by
        // canonical
        // `(module.name, package_id, source->path[, link_name])` rather than
        // per-program unit indices so `AGNI_STD_CACHE` keys are 100%
        // independent of import order.
        HashField(hasher,
                  cgu.std_instances ? "std_instance_shard" : "instance_shard");
        if (cgus.cross_unit_inline && !cgu.std_instances &&
            !program.units.empty()) {
          // G0.3 A3: instances may call into any package; which one is the root
          // decides their callees' copy class. A pure-std shard only calls std.
          HashField(hasher, "root=" + program.units[0]->package_id);
        }
        HashField(hasher, "instances=" + std::to_string(cgu.fns.size()));
        for (const auto& f : cgu.fns) {
          HashField(hasher, f.function->link_name);
        }
        std::vector<size_t> ctx_units = cgu.providers;
        ctx_units.push_back(cgu.unit);
        std::sort(ctx_units.begin(), ctx_units.end());
        ctx_units.erase(std::unique(ctx_units.begin(), ctx_units.end()),
                        ctx_units.end());
        std::sort(ctx_units.begin(), ctx_units.end(), canonical_unit_less);
        HashField(hasher, "provider-ctxs=" + std::to_string(ctx_units.size()));
        for (const auto index : ctx_units) {
          HashField(hasher, provider_ctx(index));
        }
        auto tmpls = cgu.generic_providers;
        std::sort(tmpls.begin(), tmpls.end(), canonical_generic_less);
        HashField(hasher, "generic-templates=" + std::to_string(tmpls.size()));
        for (const auto& [u, tmpl] : tmpls) {
          HashField(hasher, cached_generic_template_digest(u, *tmpl));
        }
      } else {
        HashField(hasher, "unit");
        HashField(hasher, unit_input(cgu.unit));
        if (cgus.cross_unit_inline && cgu.unit < cgus.unit_origins.size()) {
          // G0.3 A3: copy thresholds hang on the callee's origin class. A unit
          // calls only its own package and its dependencies, so its own class
          // fixes the class of every callee (a dependency object serves any
          // root but itself).
          static constexpr const char* kOrigins[] = {"origin=std", "origin=dep",
                                                     "origin=root"};
          HashField(hasher,
                    kOrigins[static_cast<size_t>(cgus.unit_origins[cgu.unit])]);
        }
        HashField(hasher, cgu.statics ? "statics=1" : "statics=0");
        HashField(hasher, "fns=" + std::to_string(cgu.fns.size()));
        for (const auto& f : cgu.fns) {
          HashField(hasher, f.function->link_name);
        }
        auto providers = cgu.providers;
        std::sort(providers.begin(), providers.end(), canonical_unit_less);
        HashField(hasher, "providers=" + std::to_string(providers.size()));
        for (const auto index : providers) {
          HashField(hasher, provider_ctx(index));
        }
        auto tmpls = cgu.generic_providers;
        std::sort(tmpls.begin(), tmpls.end(), canonical_generic_less);
        HashField(hasher, "generic-templates=" + std::to_string(tmpls.size()));
        for (const auto& [u, tmpl] : tmpls) {
          HashField(hasher, cached_generic_template_digest(u, *tmpl));
        }
      }
      // PF1.a (P-008): the transitive layout of the instances' type arguments.
      hash_layout_types(hasher, cgu.layout_types);
      if (cgu.entry && !program.units.empty()) {
        if (context.test_build || context.bench_build) {
          const auto& root = *program.units[0];
          HashField(hasher,
                    context.bench_build ? "entry-benches" : "entry-tests");
          for (const auto& unit : program.units) {
            if (unit->shipped_std || unit->package_id != root.package_id) {
              continue;
            }
            for (const auto& f : unit->module.functions) {
              if (context.test_build && f.test) {
                HashField(hasher, "t");
                HashField(hasher, unit->module.name);
                HashField(hasher, f.link_name);
                HashField(hasher, f.test_panics);
                HashField(hasher, f.test_name);
                HashField(hasher, f.test_serial ? "1" : "0");
                for (const auto& tag : f.test_tags) {
                  HashField(hasher, "tag");
                  HashField(hasher, tag);
                }
              } else if ((context.test_build || context.bench_build) &&
                         f.bench) {
                HashField(hasher, "b");
                HashField(hasher, unit->module.name);
                HashField(hasher, f.link_name);
                HashField(hasher, f.test_name);
              }
            }
          }
        } else if (context.library.empty()) {
          const bool posix = program.target &&
                             std::string_view{program.target->os} != "windows";
          bool args = false, ignore_sigpipe = false, main_thread = false,
               executable = false;
          for (const auto& unit : program.units) {
            if (!unit->shipped_std) {
              continue;
            }
            for (const auto& f : unit->module.functions) {
              for (const auto& a : f.annotations) {
                if (a.space != "runtime" || a.name != "hook" || !a.text) {
                  continue;
                }
                if (*a.text == "args") {
                  args = args || posix;
                } else if (*a.text == "ignore_sigpipe") {
                  ignore_sigpipe = ignore_sigpipe || posix;
                } else if (*a.text == "main_thread") {
                  main_thread = true;
                } else if (*a.text == "executable") {
                  executable = true;
                }
              }
            }
          }
          std::string panic_hook;
          bool panic_hook_external = false;
          for (const auto& unit : program.units) {
            for (const auto& f : unit->module.functions) {
              if (f.panic_hook) {
                panic_hook = f.link_name;
                panic_hook_external = std::none_of(
                    cgu.fns.begin(), cgu.fns.end(),
                    [&](const auto& entry) { return entry.function == &f; });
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
    HashField(hasher, cgu.entry ? "entry=1" : "entry=0");
    if (cgu.std_instances) {
      // Canonical pure-`shipped_std` shard key is independent of
      // project-specific shard ordinal / total shard count so unrelated
      // projects hit `AGNI_STD_CACHE`.
      HashField(hasher, "std_bucket=canonical");
    } else {
      HashField(hasher,
                std::to_string(cgu.bucket) + '/' + std::to_string(cgu.buckets));
    }
    keys.push_back(hasher.GetDigest());
    if (active_work) {
      // A mixed instance shard belongs to the project, even if its first
      // template happens to be std. A whole-program key belongs to the entry
      // module.
      const bool standard = cgu.instances
                                ? cgu.std_instances
                                : program.units[cgu.unit]->shipped_std;
      ++active_work->for_unit(standard).partition_keys_recomputed;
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
  const auto& unit = *program.units.at(unit_idx);
  const auto& text = unit.source->text;
  Hasher hasher;
  hasher.Update("crux-cgu-copied-fn-1\n");
  HashField(hasher, ctx);

  std::vector<const Function*> worklist{&root};
  std::unordered_set<const Function*> visited{&root};
  const size_t buckets =
      unit_idx < cgus.unit_buckets.size() ? cgus.unit_buckets[unit_idx] : 1;
  for (size_t wi = 0; wi < worklist.size(); ++wi) {
    const Function& cur = *worklist[wi];
    HashField(hasher, cur.link_name);
    const bool has_span =
        cur.span.start < cur.span.end && cur.span.end <= text.size();
    const bool has_body = cur.body &&
                          cur.body->span.start < cur.body->span.end &&
                          cur.body->span.end <= text.size();
    if (!has_span || !has_body) {
      HashField(hasher, "full-unit");
      HashField(hasher, inputs(unit_idx));
    } else {
      const auto [fn_line, fn_col] = unit.source->position(cur.span.start);
      const auto [body_line, body_col] =
          unit.source->position(cur.body->span.start);
      HashField(hasher, std::to_string(fn_line) + ':' + std::to_string(fn_col));
      HashField(hasher,
                std::to_string(body_line) + ':' + std::to_string(body_col));
      const size_t slice_start = std::min(cur.span.start, cur.body->span.start);
      const size_t slice_end = std::max(cur.span.end, cur.body->span.end);
      const std::string_view slice(text.data() + slice_start,
                                   slice_end - slice_start);
      if (auto* counter = inputs.BytesHashed()) {
        *counter += slice.size();
      }
      HashField(hasher, slice);
      HashField(hasher, cur.inline_hint);
      std::string rep;
      rep.reserve(cur.replaces_parameters.size());
      for (const bool bit : cur.replaces_parameters) {
        rep.push_back(bit ? '1' : '0');
      }
      HashField(hasher, rep);
      for (const auto& tf : cur.target_features) {
        HashField(hasher, tf);
      }
    }
    if (cur.body) {
      std::vector<std::string_view> called;
      CollectBodyCallsStmt(*cur.body, called);
      for (const auto callee_name : called) {
        const auto it = cgus.functions.find(callee_name);
        if (it == cgus.functions.end() || !it->second) {
          continue;
        }
        const Function* next = it->second;
        const auto nu = cgus.function_units.find(next);
        if (nu != cgus.function_units.end() && nu->second == unit_idx &&
            !CguVisible(cgus, *next, buckets) && visited.insert(next).second) {
          worklist.push_back(next);
        }
      }
    }
    if (cur.default_template) {
      const auto nu = cgus.function_units.find(cur.default_template);
      if (nu != cgus.function_units.end() && nu->second == unit_idx &&
          visited.insert(cur.default_template).second) {
        worklist.push_back(cur.default_template);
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
    const auto found = cgus.functions.find(name);
    const auto unit = found == cgus.functions.end()
                          ? cgus.function_units.end()
                          : cgus.function_units.find(found->second);
    if (unit == cgus.function_units.end()) {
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
      if (cgu_unit < program.units.size() && program.units[cgu_unit] &&
          !program.units[cgu_unit]->shipped_std &&
          cgu_unit < program.consumed_surfaces.size() &&
          !program.consumed_surfaces[cgu_unit].empty()) {
        const auto mit = program.consumed_surfaces[cgu_unit].find(unit->second);
        const uint8_t mask =
            (mit != program.consumed_surfaces[cgu_unit].end() &&
             valid_surface_mask(mit->second))
                ? mit->second
                : surface_facet_mask(SurfaceFacet::Decl);
        const auto split_res = unit_split_surface_hash(program, unit->second);
        if (!split_res) {
          std::fprintf(stderr, "internal error: %s\n",
                       split_res.error().c_str());
          std::fflush(stderr);
          std::abort();
        }
        HashField(hasher, ConsumedSurfaceDigest(
                              {}, unit_surface_key(program, unit->second), mask,
                              unit_has_replace_bit(program, unit->second),
                              *split_res));
      } else {
        const auto hash_res = interface_surface_hash(program, unit->second);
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
    if (f.instance) {
      // PF1.a: the clone's code depends on its type arguments' layouts.
      const auto index = cgus.instance_indices.find(&f);
      const auto layouts =
          index != cgus.instance_indices.end() &&
                  index->second < cgus.instance_layout_types.size()
              ? LayoutText(program, cgus.instance_layout_types[index->second])
              : std::string();
      if (auto* counter = inputs.BytesHashed()) {
        *counter += layouts.size();
      }
      HashField(hasher, HashBytes(layouts));
    }
  }
  return hasher.GetDigest();
}

}  // namespace crux
