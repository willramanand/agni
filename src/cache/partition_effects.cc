#include "cache/partition_effects.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "base/LengthPrefix.hpp"
#include "cache/cgu_keys.h"
#include "cache/record_fields.h"
#include "model/Ast.hpp"
#include "model/BodyEffects.hpp"
#include "model/BodySummaries.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/Unit.hpp"
#include "partition/reachability.h"
#include "platform/Environment.hpp"
#include "platform/FileStat.hpp"
#include "typed_walk.hpp"

namespace Agni {

using cache_internal::HashField;

namespace cache_internal {

std::string PartitionCompilerFingerprint(const Program& program) {
  if (program.body_summaries && !program.body_summaries->context.empty()) {
    const std::string_view ctx = program.body_summaries->context;
    const size_t nl = ctx.find('\n');
    return std::string(nl == std::string_view::npos ? ctx : ctx.substr(0, nl));
  }
  static const std::string kCached = [] {
    const auto exe = TryExecutablePath();
    if (!exe || exe->empty()) {
      return std::string();
    }
    if (const auto st = QueryFileStat(*exe)) {
      return exe->string() + ":" + std::to_string(st->m_Size) + ":" +
             std::to_string(st->m_MtimeNs) + ":" + std::to_string(st->m_CtimeNs);
    }
    return exe->string();
  }();
  return kCached;
}

namespace {

std::string EncodeRecordedEffectToken(const RecordedEffect& fx) {
  std::string out = "fx:";
  out += std::to_string(static_cast<int>(fx.kind));
  out.push_back(':');
  AppendLengthPrefixed(out, fx.primary);
  AppendLengthPrefixed(out, fx.member);
  AppendLengthPrefixed(out, std::to_string(fx.args.size()));
  for (const auto& a : fx.args) {
    AppendLengthPrefixed(out, a);
  }
  return out;
}

template <class OnName>
bool CollectMemoConcreteNominals(const Type& t, OnName&& on_name) {
  if (t.form == Type::Named && !t.element && !t.error && !t.params) {
    const std::string_view sv = t.name.str();
    if (sv.empty() ||
        (sv[0] != '(' && sv.find('.') == std::string_view::npos)) {
      return false;
    }
    if (!(t.traits && t.traits->parametric)) {
      on_name(sv);
      return false;
    }
    return true;
  }
  bool parametric = t.form == Type::Parameter ||
                    (t.traits && t.traits->parametric) ||
                    (t.form == Type::Array && t.length_expr != nullptr);
  if (t.element && CollectMemoConcreteNominals(*t.element, on_name)) {
    parametric = true;
  }
  if (t.error && CollectMemoConcreteNominals(*t.error, on_name)) {
    parametric = true;
  }
  if (t.params) {
    for (const auto& p : *t.params) {
      if (CollectMemoConcreteNominals(p, on_name)) {
        parametric = true;
      }
    }
  }
  if (!parametric && t.form == Type::Named && !t.name.empty() &&
      t.name != "void") {
    on_name(std::string_view(t.name.str()));
  }
  return parametric;
}

Digest UnitEffectMultisetDigest(const Program& program, size_t index,
                                const SummaryReachMap* summary_reach) {
  const auto& unit = *program.units.at(index);
  std::vector<std::string> items;
  auto add_type_nominals = [&](std::string_view tag, const Type& t) {
    CollectMemoConcreteNominals(t, [&](std::string_view nom) {
      std::string entry(tag);
      entry.append(nom);
      items.push_back(std::move(entry));
    });
  };
  auto add_call = [&](std::string_view tag, const InstanceCall& call) {
    std::string entry(tag);
    AppendLengthPrefixed(entry, call.generic->link_name);
    AppendLengthPrefixed(entry, std::to_string(call.args.size()));
    for (const auto& a : call.args) {
      const auto enc = encode_memo_type(program, a);
      if (!enc.empty()) {
        AppendLengthPrefixed(entry, enc);
      } else {
        AppendLengthPrefixed(entry, "?");
        AppendLengthPrefixed(entry, a.name.str());
      }
    }
    items.push_back(std::move(entry));
  };

  const bool skipped =
      program.body_summaries && program.body_summaries->Skips(index);
  const bool use_summary_fx =
      program.body_summaries && !unit.shipped_std && !unit.snapshot_hydrated &&
      (skipped || index < program.body_summaries->recorded.size());
  if (use_summary_fx) {
    const auto& fxs = skipped ? program.body_summaries->used[index]->effects
                              : program.body_summaries->recorded[index];
    for (const auto& fx : fxs) {
      items.push_back(EncodeRecordedEffectToken(fx));
    }
  }
  if (skipped && summary_reach &&
      index < program.body_summaries->predict.size()) {
    const auto& pred = program.body_summaries->predict[index];
    const std::string key(reinterpret_cast<const char*>(pred.data()),
                          pred.size());
    if (const auto u_it = summary_reach->units.find(key);
        u_it != summary_reach->units.end()) {
      for (const auto& [fn_name, sr] : u_it->second) {
        items.push_back("sr:" + fn_name);
        for (const auto& callee : sr.callees) {
          items.push_back("src:" + callee);
        }
        for (const auto& nom : sr.nominal_types) {
          items.push_back("srn:" + nom);
        }
      }
    }
  }

  auto visit_non_generic = [&](const Function& f) {
    if (!f.generics.empty()) {
      return;
    }
    add_type_nominals("sig:", f.result);
    for (const auto& p : f.parameters) {
      add_type_nominals("sig:", p.type);
    }
    if (f.async_op) {
      add_type_nominals("sig:", f.async_op->type);
    }
    if (f.summary_skipped || !f.body) {
      return;
    }
    if (use_summary_fx && SummaryPlainFunction(f)) {
      items.push_back("sr:" + f.link_name);
      std::vector<std::string> callees;
      std::vector<std::string> nominals;
      auto record_type = [&](const Type& root_type) {
        CollectMemoConcreteNominals(root_type, [&](std::string_view nom) {
          nominals.emplace_back(nom);
        });
      };
      auto record_link = [&](std::string_view link) {
        if (!link.empty()) {
          callees.emplace_back(link);
        }
      };
      record_type(f.result);
      for (const auto& p : f.parameters) {
        record_type(p.type);
      }
      if (f.async_op) {
        record_type(f.async_op->type);
      }
      if (f.async_poll) {
        record_link(f.async_poll->link_name);
      }
      if (f.async_body) {
        record_link(f.async_body->link_name);
      }
      std::function<void(const Expr&)> walk_plain = [&](const Expr& e) {
        if (!e.link_name.Empty() && e.kind != Expr::Cast) {
          record_link(e.link_name);
        }
        if (e.kind == Expr::Cast &&
            (e.dyn_interface || e.type.interface_reference() ||
             e.type.owned_closure())) {
          for (const auto& slot : e.field_names) {
            record_link(slot);
          }
          if (e.dyn_interface && !e.args.empty() && e.args[0] &&
              e.args[0]->type.element) {
            const Type& concrete = *e.args[0]->type.element;
            std::string_view key = concrete.name.str();
            if (program.structures) {
              if (const auto st = program.structures->find(concrete.name);
                  st != program.structures->end() && st->second->instance_of) {
                key = st->second->instance_of->type.name.str();
              }
            }
            if (program.enumerations && key == concrete.name.str()) {
              if (const auto en = program.enumerations->find(concrete.name);
                  en != program.enumerations->end() &&
                  en->second->instance_of) {
                key = en->second->instance_of->type.name.str();
              }
            }
            const std::string lookup_key(key);
            for (const auto& req : e.dyn_interface->requirements) {
              const auto met = program.conformance_methods.find(
                  {e.dyn_interface, lookup_key, "", req.name});
              if (met != program.conformance_methods.end() &&
                  met->second.first && met->second.first->generics.empty()) {
                record_link(met->second.first->link_name);
              }
            }
          }
        }
      };
      typed_walk::walk_reach_stmt_impl(*f.body, walk_plain, record_type);
      std::sort(callees.begin(), callees.end());
      callees.erase(std::unique(callees.begin(), callees.end()), callees.end());
      for (const auto& c : callees) {
        items.push_back("src:" + c);
      }
      std::sort(nominals.begin(), nominals.end());
      nominals.erase(std::unique(nominals.begin(), nominals.end()),
                     nominals.end());
      for (const auto& nom : nominals) {
        items.push_back("srn:" + nom);
      }
      return;
    }
    std::function<void(const Expr&)> walk_expr;
    auto on_type = [&](const Type& t) { add_type_nominals("nom:", t); };
    walk_expr = [&](const Expr& e) {
      if (e.instance_call && e.instance_call->generic &&
          !e.instance_call->generic->builtin) {
        add_call("inst:", *e.instance_call);
      }
      if (!e.link_name.Empty() && e.kind != Expr::Cast) {
        items.push_back("call:" + e.link_name.Str());
      }
      if (e.kind == Expr::Cast &&
          (e.dyn_interface || e.type.interface_reference() ||
           e.type.owned_closure())) {
        for (const auto& slot : e.field_names) {
          items.push_back("slot:" + slot);
        }
        if (e.dyn_slot_calls) {
          for (const auto& call : *e.dyn_slot_calls) {
            if (call && call->generic && !call->generic->builtin) {
              add_call("dyn:", *call);
            }
          }
        }
      }
    };
    typed_walk::walk_reach_stmt_impl(*f.body, walk_expr, on_type);
  };
  for (const auto& f : unit.module.functions) {
    visit_non_generic(f);
  }
  for (const auto& fp : unit.module.synthesized_methods) {
    visit_non_generic(*fp);
  }
  for (const auto& g : unit.module.globals) {
    if (g.is_static) {
      add_type_nominals("stat:", g.type);
    }
  }

  std::sort(items.begin(), items.end());
  Hasher hasher;
  hasher.Update("crux-unit-fx-multiset-1\n");
  HashField(hasher, std::to_string(items.size()));
  for (const auto& item : items) {
    HashField(hasher, item);
  }
  return hasher.GetDigest();
}

}  // namespace

Digest UnitPlacementDigest(const Digest& secret, const Program& program,
                           size_t index, const SummaryReachMap* summary_reach) {
  const auto& unit = *program.units.at(index);
  const auto& text = unit.source->m_Text;
  Hasher hasher(secret);
  hasher.Update("crux-unit-placement-2\n");
  HashField(hasher, UnitProviderContextDigest(program, index));
  // PartitionMemo caches the exact per-CGU `non_generic_fns` list, so include
  // every function's link_name (including private helpers and closures omitted
  // from the downstream provider ctx).
  HashField(hasher, "allfns=" + std::to_string(unit.module.functions.size()));
  for (const auto& f : unit.module.functions) {
    HashField(hasher, f.link_name);
  }
  HashField(hasher, "allsynth=" +
                        std::to_string(unit.module.synthesized_methods.size()));
  for (const auto& fp : unit.module.synthesized_methods) {
    if (fp) {
      HashField(hasher, fp->link_name);
    }
  }
  HashField(hasher, UnitEffectMultisetDigest(program, index, summary_reach));

  // Generic template body slices (unit_provider_context_digest masks generic
  // bodies).
  std::vector<const Function*> templates;
  for (const auto& f : unit.module.functions) {
    if (!f.generics.empty()) {
      templates.push_back(&f);
    }
  }
  for (const auto& fp : unit.module.synthesized_methods) {
    if (!fp->generics.empty()) {
      templates.push_back(fp.get());
    }
  }
  HashField(hasher, "tpls=" + std::to_string(templates.size()));
  for (const Function* tmpl : templates) {
    HashField(hasher, tmpl->link_name);
    const bool has_span =
        tmpl->span.m_Start < tmpl->span.m_End && tmpl->span.m_End <= text.size();
    const bool has_body = tmpl->body &&
                          tmpl->body->span.m_Start < tmpl->body->span.m_End &&
                          tmpl->body->span.m_End <= text.size();
    if (!has_span || !has_body) {
      HashField(hasher, "no-slice");
    } else {
      const auto [fn_line, fn_col] = unit.source->Position(tmpl->span.m_Start);
      const auto [body_line, body_col] =
          unit.source->Position(tmpl->body->span.m_Start);
      HashField(hasher, std::to_string(fn_line) + ':' + std::to_string(fn_col));
      HashField(hasher,
                std::to_string(body_line) + ':' + std::to_string(body_col));
      const size_t s0 = std::min(tmpl->span.m_Start, tmpl->body->span.m_Start);
      const size_t s1 = std::max(tmpl->span.m_End, tmpl->body->span.m_End);
      HashField(hasher, HashBytes(std::string_view(text.data() + s0, s1 - s0)));
    }
  }

  // D36 LPT bucket assignment weights when unit exceeds 64 KiB.
  constexpr size_t kBucketBytes = 65536;
  const size_t bytes = text.size();
  const size_t buckets =
      std::max<size_t>(1, bytes == 0 ? 0 : (bytes - 1) / kBucketBytes + 1);
  HashField(hasher, "buckets=" + std::to_string(buckets));
  if (buckets > 1) {
    auto hash_fn_weight = [&](const Function& f) {
      if (!f.generics.empty()) {
        return;
      }
      const size_t sw =
          f.span.m_End > f.span.m_Start ? f.span.m_End - f.span.m_Start : 0;
      const size_t pw =
          f.async_poll && f.async_poll->span.m_End > f.async_poll->span.m_Start
              ? f.async_poll->span.m_End - f.async_poll->span.m_Start
              : 0;
      HashField(hasher, f.link_name);
      HashField(hasher, std::to_string(sw + 64 + pw));
    };
    for (const auto& f : unit.module.functions) {
      hash_fn_weight(f);
    }
    for (const auto& fp : unit.module.synthesized_methods) {
      hash_fn_weight(*fp);
    }
  }
  return hasher.GetDigest();
}

Digest DigestFromRaw(std::string_view raw) {
  Digest out{};
  if (raw.size() == out.size()) {
    std::memcpy(out.data(), raw.data(), out.size());
  }
  return out;
}

}  // namespace cache_internal

}  // namespace Agni
