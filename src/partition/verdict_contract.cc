#include "partition/verdict_contract.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

#include "base/Hash.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/StorePlan.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "partition/verdict_fields.h"
#include "source/SourceFile.hpp"

namespace Agni {

namespace verdict_internal {
void HashWide(Hasher& h, Wide w) {
  std::array<uint64_t, 4> words{};
  static_assert(sizeof(Wide) == sizeof(words));
  std::memcpy(words.data(), &w, sizeof(words));
  h.Update(words.data(), sizeof(words));
}

void HashWideConst(Hasher& h, const WideConstant& wc) {
  VerdictU64(h, wc ? 1u : 0u);
  if (wc) {
    HashWide(h, *wc);
  }
}

void HashStorePlan(Hasher& h, const StorePlan& plan) {
  VerdictU64(h, plan ? plan->size() : 0);
  if (plan) {
    for (const auto& si : *plan) {
      VerdictU64(h, si.dest);
      VerdictU64(h, (si.exact ? 1u : 0u) | (si.whole ? 2u : 0u) |
                        (si.opaque ? 4u : 0u));
      VerdictU64(h, si.sources.size());
      for (const auto& src : si.sources) {
        VerdictU64(h, src.index);
        VerdictU64(h, static_cast<uint64_t>(src.kind));
      }
    }
  }
}

void HashTypeStructural(Hasher& h, const Type& t, int depth) {
  if (depth > 32) {
    VerdictField(h, "#depth");
    return;
  }
  VerdictU64(h, static_cast<uint64_t>(t.form));
  VerdictField(h, t.name.str());
  VerdictU64(h, t.length);
  VerdictField(h, t.length_text);
  VerdictU64(h, t.borrow_parameter() ? 1u : 0u);
  VerdictU64(h, t.copyable() ? 1u : 0u);
  if (t.traits) {
    uint64_t bits = 0;
    bits |= (t.traits->copyable ? 1ull : 0ull) << 0;
    bits |= (t.traits->cleanup ? 1ull : 0ull) << 1;
    bits |= (t.traits->destructor ? 1ull : 0ull) << 2;
    bits |= (t.traits->enumeration ? 1ull : 0ull) << 3;
    bits |= (t.traits->results ? 1ull : 0ull) << 4;
    bits |= (t.traits->parametric ? 1ull : 0ull) << 5;
    bits |= (t.traits->never_drops ? 1ull : 0ull) << 6;
    bits |= (t.traits->interior_root ? 1ull : 0ull) << 7;
    bits |= (t.traits->interior ? 1ull : 0ull) << 8;
    bits |= (t.traits->borrows ? 1ull : 0ull) << 9;
    bits |= (t.traits->mutable_borrows ? 1ull : 0ull) << 10;
    bits |= (t.traits->loan_drop ? 1ull : 0ull) << 11;
    bits |= (t.traits->linear_root ? 1ull : 0ull) << 12;
    bits |= (t.traits->linear ? 1ull : 0ull) << 13;
    bits |= (t.traits->released_linear ? 1ull : 0ull) << 14;
    bits |= (t.traits->share ? 1ull : 0ull) << 15;
    bits |= (t.traits->transfer ? 1ull : 0ull) << 16;
    bits |= (t.traits->reload_safe ? 1ull : 0ull) << 17;
    bits |= (t.traits->plain ? 1ull : 0ull) << 18;
    bits |= (t.traits->zero_valid ? 1ull : 0ull) << 19;
    VerdictU64(h, bits);
  }
  if (t.element) {
    HashTypeStructural(h, *t.element, depth + 1);
  }
  if (t.error) {
    HashTypeStructural(h, *t.error, depth + 1);
  }
  if (t.params) {
    VerdictU64(h, t.params->size());
    for (const auto& p : *t.params) {
      HashTypeStructural(h, p, depth + 1);
    }
  }
}

namespace {
void HashAstStructural(Hasher& h, const Stmt& root) {
  struct AstHasher {
    Hasher& h;
    void HashExpression(const Expr& e) {
      VerdictU64(h, static_cast<uint64_t>(e.kind));
      VerdictField(h, e.text);
      VerdictField(h, e.link_name);
      VerdictField(h, e.type.name.str());
      VerdictField(h, e.cast_type->name.str());
      VerdictU64(h, static_cast<uint64_t>(e.literal));
      VerdictU64(h, static_cast<uint64_t>(e.inferred_capture ? 1 : 0));
      VerdictU64(h, static_cast<uint64_t>(e.mutable_place ? 1 : 0));
      HashWideConst(h, e.constant);
      if (e.instance_call && e.instance_call->generic) {
        VerdictField(h, e.instance_call->generic->link_name);
        VerdictU64(h, e.instance_call->args.size());
        for (const auto& a : e.instance_call->args) {
          VerdictField(h, a.name.str());
        }
      }
      VerdictU64(h, e.args.size());
      for (const auto& a : e.args) {
        if (a) {
          HashExpression(*a);
        }
      }
      VerdictU64(h, e.arms.size());
      for (const auto& arm : e.arms) {
        if (arm) {
          if (arm->guard) {
            HashExpression(*arm->guard);
          }
          if (arm->expr) {
            HashExpression(*arm->expr);
          }
          if (arm->body) {
            HashStatement(*arm->body);
          }
        }
      }
    }
    void HashStatement(const Stmt& st) {
      VerdictU64(h, static_cast<uint64_t>(st.kind));
      VerdictU64(h, st.mutable_binding ? 1u : 0u);
      VerdictField(h, st.name.Str());
      VerdictField(h, st.type.name.str());
      if (st.const_for) {
        VerdictU64(h, static_cast<uint64_t>(st.const_for->kind));
        VerdictField(h, st.const_for->param_name);
        VerdictField(h, st.const_for->target_type.name.str());
      }
      if (st.init) {
        HashStatement(*st.init);
      }
      if (st.condition) {
        HashExpression(*st.condition);
      }
      if (st.place) {
        HashExpression(*st.place);
      }
      if (st.expr) {
        HashExpression(*st.expr);
      }
      if (st.increment) {
        HashStatement(*st.increment);
      }
      VerdictU64(h, st.statements.size());
      for (const auto& ch : st.statements) {
        if (ch) {
          HashStatement(*ch);
        }
      }
      if (st.body) {
        HashStatement(*st.body);
      }
      if (st.otherwise) {
        HashStatement(*st.otherwise);
      }
    }
  } walker{h};
  walker.HashStatement(root);
}
}  // namespace
void HashReceiverView(Hasher& h, const ReceiverView& rv) {
  VerdictU64(h, rv.active ? 1u : 0u);
  VerdictU64(h, rv.entries.size());
  for (const auto& entry : rv.entries) {
    VerdictU64(h, entry.exclusive ? 1u : 0u);
    VerdictU64(h, entry.field_indices.size());
    for (const auto fi : entry.field_indices) {
      VerdictU64(h, fi);
    }
    VerdictU64(h, entry.field_names.size());
    for (const auto& fn : entry.field_names) {
      VerdictField(h, fn);
    }
  }
}

void HashFnContract(Hasher& h, const Function& f) {
  VerdictField(h, f.link_name);
  uint64_t flags = 0;
  flags |= (f.public_symbol ? 1ull : 0ull) << 0;
  flags |= (f.closure ? 1ull : 0ull) << 1;
  flags |= (f.never_result ? 1ull : 0ull) << 2;
  flags |= (f.unsafe_function ? 1ull : 0ull) << 3;
  flags |= (f.async_function ? 1ull : 0ull) << 4;
  flags |= (f.const_fn ? 1ull : 0ull) << 5;
  flags |= (f.fresh_loan ? 1ull : 0ull) << 6;
  flags |= (f.carried_view ? 1ull : 0ull) << 7;
  flags |= (f.linear_consumer ? 1ull : 0ull) << 8;
  flags |= (f.scope_body ? 1ull : 0ull) << 9;
  flags |= (f.receiver ? 1ull : 0ull) << 10;
  flags |= (f.receiver_view_written ? 1ull : 0ull) << 11;
  VerdictU64(h, flags);
  VerdictField(h, f.inline_hint);
  VerdictU64(h, static_cast<uint64_t>(f.abi));
  VerdictU64(h, static_cast<uint64_t>(f.c_abi));
  VerdictField(h, f.borrow_from);
  VerdictU64(h, f.borrow_source ? *f.borrow_source + 1 : 0);
  HashStorePlan(h, f.store_into);
  VerdictU64(h, f.store_result ? 1u : 0u);
  VerdictU64(h, f.replaces_parameters.size());
  for (const bool bit : f.replaces_parameters) {
    VerdictU64(h, bit ? 1u : 0u);
  }
  VerdictU64(h, f.receiver_view_entries.size());
  for (const auto& rve : f.receiver_view_entries) {
    VerdictField(h, rve);
  }
  HashReceiverView(h, f.exported_receiver_view);
  HashTypeStructural(h, f.result);
  VerdictU64(h, f.parameters.size());
  for (const auto& p : f.parameters) {
    VerdictField(h, p.name);
    VerdictU64(h, p.mutable_binding ? 1u : 0u);
    HashTypeStructural(h, p.type);
  }
  VerdictU64(h, f.generics.size());
  for (const auto& gp : f.generics) {
    VerdictField(h, gp.name);
    VerdictU64(h, gp.copy_bound ? 1u : 0u);
    VerdictU64(h, gp.plain_bound ? 1u : 0u);
    VerdictU64(h, gp.share_bound ? 1u : 0u);
    VerdictU64(h, gp.transfer_bound ? 1u : 0u);
    VerdictU64(h, gp.reload_safe_bound ? 1u : 0u);
    VerdictU64(h, gp.record_bound ? 1u : 0u);
    VerdictU64(h, gp.enum_bound ? 1u : 0u);
    VerdictU64(h, gp.const_type ? 1u : 0u);
    if (gp.const_type) {
      HashTypeStructural(h, *gp.const_type);
    }
    VerdictU64(h, gp.interfaces.size());
    for (const auto& [iu, iface] : gp.interfaces) {
      (void)iu;
      if (iface) {
        VerdictField(h, iface->module_name);
        VerdictField(h, iface->name);
      }
    }
    if (gp.fn_signature) {
      HashTypeStructural(h, *gp.fn_signature);
    }
  }
}

void HashFnSourceOrAst(const Program& program, size_t unit, const Function& f,
                       Hasher& h) {
  bool hashed_source = false;
  if (unit < program.units.size() && program.units[unit]->source &&
      f.span.m_Start < f.span.m_End &&
      f.span.m_End <= program.units[unit]->source->m_Text.size() && !f.closure) {
    VerdictField(h, std::string_view(program.units[unit]->source->m_Text)
                        .substr(f.span.m_Start, f.span.m_End - f.span.m_Start));
    hashed_source = true;
  }
  if (!hashed_source && f.body) {
    HashAstStructural(h, *f.body);
  }
  VerdictU64(h, f.closure_captures.size());
  for (const auto& cap : f.closure_captures) {
    VerdictField(h, cap.name);
    VerdictU64(h, (cap.moved ? 1u : 0u) | (cap.consumed ? 2u : 0u));
    for (const auto& m : cap.methods) {
      VerdictField(h, m);
    }
  }
  for (const auto& mv : f.closure_moves) {
    VerdictField(h, mv);
  }
}
}  // namespace verdict_internal

}  // namespace Agni
