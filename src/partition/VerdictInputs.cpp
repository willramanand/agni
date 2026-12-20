#include "partition/VerdictInputs.hpp"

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
#include "partition/InstanceWalk.hpp"
#include "partition/Instantiator.hpp"
#include "partition/Partition.hpp"
#include "partition/VerdictContract.hpp"
#include "partition/VerdictDependencies.hpp"
#include "partition/VerdictFields.hpp"
#include "sema/Substitution.hpp"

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
    VerdictField(h, EncodeMemoType(program, arg));
    HashTypeStructural(h, arg);
    if (arg.m_Form == Type::Form::Named && program.m_Structures) {
      if (const auto sit = program.m_Structures->find(arg.m_Name);
          sit != program.m_Structures->end() && sit->second->m_Closure) {
        const Function& cf = *sit->second->m_Closure;
        VerdictU64(h, sit->second->m_ClosureMutable ? 1u : 0u);
        VerdictU64(h, sit->second->m_ClosureOnce ? 1u : 0u);
        HashFnContract(h, cf);
        const auto cu_it = fn_unit_map.find(cf.m_LinkName);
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
  HashLayoutAndCaps(program, h, f.m_Result, seen_nominals);
  for (const auto& p : f.m_Parameters) {
    HashLayoutAndCaps(program, h, p.m_Type, seen_nominals);
  }
  if (f.m_AsyncOp) {
    HashLayoutAndCaps(program, h, f.m_AsyncOp->m_Type, seen_nominals);
  }
  if (f.m_Body) {
    struct NomVisit {
      const Program& program;
      Hasher& h;
      std::unordered_set<std::string>& seen;
      void operator()(const Expr& e) {
        HashLayoutAndCaps(program, h, e.m_Type, seen);
        if (e.m_Kind == Expr::Kind::Cast) {
          HashLayoutAndCaps(program, h, e.m_CastType, seen);
        }
      }
      void operator()(const Stmt& st) {
        HashLayoutAndCaps(program, h, st.m_Type, seen);
      }
    } nv{program, h, seen_nominals};
    WalkStmt(*f.m_Body, nv);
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
  for (size_t gi = 0; gi < tmpl.m_Generics.size() && gi < args.size(); ++gi) {
    for (const auto& [iu, iface] : tmpl.m_Generics[gi].m_Interfaces) {
      (void)iu;
      if (iface) {
        HashConformanceFor(program, *iface, args[gi], fn_unit_map, h);
      }
    }
  }
  if (f.m_Body) {
    struct ImplVisit {
      const Program& program;
      const std::unordered_map<std::string_view, size_t>& fn_unit_map;
      const std::unordered_map<std::string_view, const Function*>& result_fns;
      const std::unordered_map<std::string_view, const Function*>& non_inst_fns;
      const std::unordered_set<const Function*>& instance_fns;
      Hasher& h;
      std::set<std::string> seen_links;
      void operator()(const Expr& e) {
        if (!e.m_LinkName.Empty() && e.m_Kind != Expr::Kind::Cast &&
            seen_links.insert(e.m_LinkName.Str()).second) {
          VerdictField(h, e.m_LinkName.Str());
          const Function* callee = nullptr;
          if (const auto rfit = result_fns.find(e.m_LinkName);
              rfit != result_fns.end() && rfit->second) {
            callee = rfit->second;
          } else if (const auto nfit = non_inst_fns.find(e.m_LinkName);
                     nfit != non_inst_fns.end() && nfit->second) {
            callee = nfit->second;
          }
          if (callee && !instance_fns.contains(callee)) {
            HashFnContract(h, *callee);
          }
        }
        if (e.m_Kind == Expr::Kind::Cast && e.m_DynInterface) {
          VerdictField(h, e.m_DynInterface->m_Name);
          for (const auto& slot : e.m_FieldNames) {
            VerdictField(h, slot);
          }
          if (!e.m_Args.empty() && e.m_Args[0] && e.m_Args[0]->m_Type.m_Element) {
            HashConformanceFor(program, *e.m_DynInterface,
                               *e.m_Args[0]->m_Type.m_Element, fn_unit_map, h);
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
    WalkStmt(*f.m_Body, iv);
  }
  return h.GetDigest();
}

Digest ConstantDigest(const std::vector<Type>& args, const Function& f) {
  Hasher h;
  h.Update("iver-const-1\n");
  for (size_t ai = 0; ai < args.size(); ++ai) {
    if (IsConstArgument(args[ai])) {
      VerdictU64(h, ai);
      VerdictField(h, args[ai].m_Name.Str());
      HashWide(h, ConstArgumentValue(args[ai]));
    }
  }
  if (f.m_Body) {
    struct ConstVisit {
      Hasher& h;
      void operator()(const Expr& e) {
        if (e.m_Kind == Expr::Kind::Integer || e.m_Kind == Expr::Kind::Boolean ||
            (e.m_Kind == Expr::Kind::PointerMethod && e.m_Text == "static_assert")) {
          VerdictField(h, e.m_Text);
          HashWideConst(h, e.m_Constant);
        }
        if (e.m_Type.m_Form == Type::Form::Array) {
          VerdictU64(h, e.m_Type.m_Length);
        }
      }
      void operator()(const Stmt& st) {
        if (st.m_Type.m_Form == Type::Form::Array) {
          VerdictU64(h, st.m_Type.m_Length);
        }
      }
    } cv{h};
    WalkStmt(*f.m_Body, cv);
  }
  return h.GetDigest();
}

Digest ReceiverDigest(const Function& f) {
  Hasher h;
  h.Update("iver-recv-1\n");
  HashTypeStructural(h, f.m_Result);
  VerdictU64(h, f.m_Parameters.size());
  for (const auto& p : f.m_Parameters) {
    VerdictU64(h, p.m_MutableBinding ? 1u : 0u);
    HashTypeStructural(h, p.m_Type);
  }
  VerdictField(h, f.m_BorrowFrom);
  VerdictU64(h, f.m_BorrowSource ? *f.m_BorrowSource + 1 : 0);
  HashStorePlan(h, f.m_StoreInto);
  VerdictU64(h, f.m_StoreResult ? 1u : 0u);
  VerdictU64(h, f.m_LinearConsumer ? 1u : 0u);
  VerdictU64(h, f.m_FreshLoan ? 1u : 0u);
  VerdictU64(h, f.m_CarriedView ? 1u : 0u);
  HashReceiverView(h, f.m_ExportedReceiverView);
  VerdictU64(h, f.m_AsyncFunction ? 1u : 0u);
  VerdictField(h,
               f.m_AsyncOp ? f.m_AsyncOp->m_Type.m_Name.Str() : std::string_view{});
  VerdictField(h, f.m_AsyncBody ? f.m_AsyncBody->m_LinkName : std::string_view{});
  return h.GetDigest();
}
}  // namespace

std::vector<InstanceVerdictKeyInputs> BuildVerdictInputs(
    const Program& program, const Instantiator& inst, const Partition& result,
    const Digest& slot_key) {
  const size_t n = result.instances.size();
  std::unordered_map<std::string_view, size_t> fn_unit_map;
  std::unordered_map<std::string_view, const Function*> non_inst_fn_map;
  for (size_t u = 0; u < program.m_Units.size(); ++u) {
    for (const auto& fn : program.m_Units[u]->m_Module.m_Functions) {
      fn_unit_map.emplace(fn.m_LinkName, u);
      non_inst_fn_map.emplace(fn.m_LinkName, &fn);
    }
    for (const auto& sfn : program.m_Units[u]->m_Module.m_SynthesizedMethods) {
      fn_unit_map.emplace(sfn->m_LinkName, u);
      non_inst_fn_map.emplace(sfn->m_LinkName, sfn.get());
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
    const bool is_poll = f.m_AsyncBody != nullptr;

    auto& ki = key_inputs[i];
    ki.slot_digest = slot_key;
    ki.instance_id = tmpl->m_LinkName + (is_poll ? "$poll(" : "(");
    for (size_t ai = 0; ai < args.size(); ++ai) {
      if (ai > 0) {
        ki.instance_id.push_back(',');
      }
      const std::string enc = EncodeMemoType(program, args[ai]);
      ki.instance_id += enc.empty() ? args[ai].m_Name.Str() : enc;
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
