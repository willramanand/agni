#include "partition/verdict_inputs.h"

#include <cstddef>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/Unit.hpp"
#include "partition/instance_walk.h"
#include "partition/instantiator.h"
#include "partition/partition.h"
#include "partition/verdict_contract.h"
#include "partition/verdict_dependencies.h"
#include "partition/verdict_fields.h"
#include "sema/substitution.h"

namespace Agni {

using verdict_internal::HashConformanceFor;
using verdict_internal::HashFnContract;
using verdict_internal::HashFnSourceOrAst;
using verdict_internal::HashLayoutAndCaps;
using verdict_internal::HashReceiverView;
using verdict_internal::HashStorePlan;
using verdict_internal::HashTypeStructural;
using verdict_internal::HashWide;
using verdict_internal::HashWideConst;

namespace {
Digest SubstitutionDigest(
    const Program& program, const std::vector<Type>& args,
    const std::unordered_map<std::string_view, size_t>& fn_unit_map,
    size_t tmpl_unit) {
  Hasher h;
  h.Update("iver-sub-1\n");
  VerdictU64(h, args.size());
  for (const auto& arg : args) {
    VerdictField(h, encode_memo_type(program, arg));
    HashTypeStructural(h, arg);
    if (arg.form == Type::Named && program.structures) {
      if (const auto sit = program.structures->find(arg.name);
          sit != program.structures->end() && sit->second->closure) {
        const Function& cf = *sit->second->closure;
        VerdictU64(h, sit->second->closure_mutable ? 1u : 0u);
        VerdictU64(h, sit->second->closure_once ? 1u : 0u);
        HashFnContract(h, cf);
        const auto cu_it = fn_unit_map.find(cf.link_name);
        HashFnSourceOrAst(
            program, cu_it != fn_unit_map.end() ? cu_it->second : tmpl_unit, cf,
            h);
      }
    }
  }
  return h.GetDigest();
}

Digest LayoutDigest(const Program& program, const std::vector<Type>& args,
                    const Function& f) {
  Hasher h;
  h.Update("iver-layout-1\n");
  std::unordered_set<std::string> seen_nominals;
  for (const auto& arg : args) {
    HashLayoutAndCaps(program, h, arg, seen_nominals);
  }
  HashLayoutAndCaps(program, h, f.result, seen_nominals);
  for (const auto& p : f.parameters) {
    HashLayoutAndCaps(program, h, p.type, seen_nominals);
  }
  if (f.async_op) {
    HashLayoutAndCaps(program, h, f.async_op->type, seen_nominals);
  }
  if (f.body) {
    struct NomVisit {
      const Program& program;
      Hasher& h;
      std::unordered_set<std::string>& seen;
      void operator()(const Expr& e) {
        HashLayoutAndCaps(program, h, e.type, seen);
        if (e.kind == Expr::Cast) {
          HashLayoutAndCaps(program, h, e.cast_type, seen);
        }
      }
      void operator()(const Stmt& st) {
        HashLayoutAndCaps(program, h, st.type, seen);
      }
    } nv{program, h, seen_nominals};
    WalkStmt(*f.body, nv);
  }
  return h.GetDigest();
}

Digest ImplementationDigest(
    const Program& program, const std::vector<Type>& args, const Function& f,
    const Function& tmpl,
    const std::unordered_map<std::string_view, size_t>& fn_unit_map,
    const Partition& result,
    const std::unordered_map<std::string_view, const Function*>&
        non_inst_fn_map,
    const std::unordered_set<const Function*>& instance_fn_set) {
  Hasher h;
  h.Update("iver-impl-1\n");
  for (size_t gi = 0; gi < tmpl.generics.size() && gi < args.size(); ++gi) {
    for (const auto& [iu, iface] : tmpl.generics[gi].interfaces) {
      (void)iu;
      if (iface) {
        HashConformanceFor(program, *iface, args[gi], fn_unit_map, h);
      }
    }
  }
  if (f.body) {
    struct ImplVisit {
      const Program& program;
      const std::unordered_map<std::string_view, size_t>& fn_unit_map;
      const std::unordered_map<std::string_view, const Function*>& result_fns;
      const std::unordered_map<std::string_view, const Function*>& non_inst_fns;
      const std::unordered_set<const Function*>& instance_fns;
      Hasher& h;
      std::set<std::string> seen_links;
      void operator()(const Expr& e) {
        if (!e.link_name.Empty() && e.kind != Expr::Cast &&
            seen_links.insert(e.link_name.Str()).second) {
          VerdictField(h, e.link_name.Str());
          const Function* callee = nullptr;
          if (const auto rfit = result_fns.find(e.link_name);
              rfit != result_fns.end() && rfit->second) {
            callee = rfit->second;
          } else if (const auto nfit = non_inst_fns.find(e.link_name);
                     nfit != non_inst_fns.end() && nfit->second) {
            callee = nfit->second;
          }
          if (callee && !instance_fns.contains(callee)) {
            HashFnContract(h, *callee);
          }
        }
        if (e.kind == Expr::Cast && e.dyn_interface) {
          VerdictField(h, e.dyn_interface->name);
          for (const auto& slot : e.field_names) {
            VerdictField(h, slot);
          }
          if (!e.args.empty() && e.args[0] && e.args[0]->type.element) {
            HashConformanceFor(program, *e.dyn_interface,
                               *e.args[0]->type.element, fn_unit_map, h);
          }
        }
      }
      void operator()(const Stmt&) {}
    } iv{program,
         fn_unit_map,
         result.functions,
         non_inst_fn_map,
         instance_fn_set,
         h,
         {}};
    WalkStmt(*f.body, iv);
  }
  return h.GetDigest();
}

Digest ConstantDigest(const std::vector<Type>& args, const Function& f) {
  Hasher h;
  h.Update("iver-const-1\n");
  for (size_t ai = 0; ai < args.size(); ++ai) {
    if (IsConstArgument(args[ai])) {
      VerdictU64(h, ai);
      VerdictField(h, args[ai].name.str());
      HashWide(h, const_argument_value(args[ai]));
    }
  }
  if (f.body) {
    struct ConstVisit {
      Hasher& h;
      void operator()(const Expr& e) {
        if (e.kind == Expr::Integer || e.kind == Expr::Boolean ||
            (e.kind == Expr::PointerMethod && e.text == "static_assert")) {
          VerdictField(h, e.text);
          HashWideConst(h, e.constant);
        }
        if (e.type.form == Type::Array) {
          VerdictU64(h, e.type.length);
        }
      }
      void operator()(const Stmt& st) {
        if (st.type.form == Type::Array) {
          VerdictU64(h, st.type.length);
        }
      }
    } cv{h};
    WalkStmt(*f.body, cv);
  }
  return h.GetDigest();
}

Digest ReceiverDigest(const Function& f) {
  Hasher h;
  h.Update("iver-recv-1\n");
  HashTypeStructural(h, f.result);
  VerdictU64(h, f.parameters.size());
  for (const auto& p : f.parameters) {
    VerdictU64(h, p.mutable_binding ? 1u : 0u);
    HashTypeStructural(h, p.type);
  }
  VerdictField(h, f.borrow_from);
  VerdictU64(h, f.borrow_source ? *f.borrow_source + 1 : 0);
  HashStorePlan(h, f.store_into);
  VerdictU64(h, f.store_result ? 1u : 0u);
  VerdictU64(h, f.linear_consumer ? 1u : 0u);
  VerdictU64(h, f.fresh_loan ? 1u : 0u);
  VerdictU64(h, f.carried_view ? 1u : 0u);
  HashReceiverView(h, f.exported_receiver_view);
  VerdictU64(h, f.async_function ? 1u : 0u);
  VerdictField(h,
               f.async_op ? f.async_op->type.name.str() : std::string_view{});
  VerdictField(h, f.async_body ? f.async_body->link_name : std::string_view{});
  return h.GetDigest();
}
}  // namespace

std::vector<InstanceVerdictKeyInputs> BuildVerdictInputs(
    const Program& program, const Instantiator& inst, const Partition& result,
    const Digest& slot_key) {
  const size_t n = result.instances.size();
  std::unordered_map<std::string_view, size_t> fn_unit_map;
  std::unordered_map<std::string_view, const Function*> non_inst_fn_map;
  for (size_t u = 0; u < program.units.size(); ++u) {
    for (const auto& fn : program.units[u]->module.functions) {
      fn_unit_map.emplace(fn.link_name, u);
      non_inst_fn_map.emplace(fn.link_name, &fn);
    }
    for (const auto& sfn : program.units[u]->module.synthesized_methods) {
      fn_unit_map.emplace(sfn->link_name, u);
      non_inst_fn_map.emplace(sfn->link_name, sfn.get());
    }
  }
  std::unordered_set<const Function*> instance_fn_set;
  instance_fn_set.reserve(result.instances.size());
  for (const auto& inst_fn : result.instances) {
    if (inst_fn) {
      instance_fn_set.insert(inst_fn.get());
    }
  }

  std::unordered_map<const Function*, Digest> tmpl_digest_cache;
  auto compute_tmpl_digest = [&](const Function& tmpl, size_t unit,
                                 bool is_poll) -> Digest {
    if (!is_poll) {
      if (const auto it = tmpl_digest_cache.find(&tmpl);
          it != tmpl_digest_cache.end()) {
        return it->second;
      }
    }
    Hasher h;
    h.Update("iver-tmpl-1\n");
    VerdictU64(h, is_poll ? 1u : 0u);
    HashFnContract(h, tmpl);
    HashFnSourceOrAst(program, unit, tmpl, h);
    const Digest d = h.GetDigest();
    if (!is_poll) {
      tmpl_digest_cache.emplace(&tmpl, d);
    }
    return d;
  };

  std::vector<InstanceVerdictKeyInputs> key_inputs(n);

  for (size_t i = 0; i < n; ++i) {
    const auto& f = *result.instances[i];
    const Function* tmpl = i < inst.templates_.size() && inst.templates_[i]
                               ? inst.templates_[i]
                               : &f;
    const size_t tmpl_unit =
        i < inst.owners_.size() ? inst.owners_[i] : result.instance_units[i];
    static const std::vector<Type> kEmptyArgs;
    const auto& args = i < inst.args_of_.size() ? inst.args_of_[i] : kEmptyArgs;
    const bool is_poll = f.async_body != nullptr;

    auto& ki = key_inputs[i];
    ki.slot_digest = slot_key;
    ki.instance_id = tmpl->link_name + (is_poll ? "$poll(" : "(");
    for (size_t ai = 0; ai < args.size(); ++ai) {
      if (ai > 0) {
        ki.instance_id.push_back(',');
      }
      const std::string enc = encode_memo_type(program, args[ai]);
      ki.instance_id += enc.empty() ? args[ai].name.str() : enc;
    }
    ki.instance_id.push_back(')');

    // 1. Template fingerprint
    ki.template_digest = compute_tmpl_digest(*tmpl, tmpl_unit, is_poll);

    ki.substitution_digest =
        SubstitutionDigest(program, args, fn_unit_map, tmpl_unit);
    ki.layout_digest = LayoutDigest(program, args, f);
    ki.impl_digest =
        ImplementationDigest(program, args, f, *tmpl, fn_unit_map, result,
                             non_inst_fn_map, instance_fn_set);
    ki.const_digest = ConstantDigest(args, f);
    ki.receiver_result_digest = ReceiverDigest(f);
  }
  return key_inputs;
}

}  // namespace Agni
