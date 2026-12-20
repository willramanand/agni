#include "sema/body/worker_outcome.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>

#include "model/Ast.hpp"
#include "model/Clone.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"

namespace Agni {

namespace {
class SymbolRemapper {
 public:
  SymbolRemapper(int32_t old_base, int32_t allocated, int32_t new_base)
      : old_base_(old_base),
        old_end_(static_cast<int64_t>(old_base) +
                 static_cast<int64_t>(allocated)),
        new_base_(new_base) {}
  void Apply(Function& fn) const {
    if (old_base_ == new_base_) {
      return;
    }
    for (auto& p : fn.parameters) {
      Shift(p.symbol);
    }
    for (auto& pm : fn.partial_moves) {
      Shift(pm.first);
    }
    if (fn.body) {
      Walk(*fn.body);
    }
  }

 private:
  void Shift(int& id) const {
    if (id >= old_base_ && static_cast<int64_t>(id) < old_end_) {
      id = new_base_ + (id - old_base_);
    }
  }
  void Walk(Expr& e) const {
    if (e.kind == Expr::Name || e.kind == Expr::Temporary ||
        e.kind == Expr::PlaceValue) {
      Shift(e.symbol);
    }
    for (auto& a : e.args) {
      if (a) {
        Walk(*a);
      }
    }
    for (auto& arm : e.arms) {
      if (!arm) {
        continue;
      }
      for (int& s : arm->symbols) {
        Shift(s);
      }
      if (arm->guard) {
        Walk(*arm->guard);
      }
      if (arm->expr) {
        Walk(*arm->expr);
      }
      if (arm->body) {
        Walk(*arm->body);
      }
    }
  }
  void Walk(Stmt& st) const {
    Shift(st.symbol);
    if (st.const_for && st.const_for->parent_variant_symbol >= old_base_ &&
        static_cast<int64_t>(st.const_for->parent_variant_symbol) < old_end_) {
      auto cf = std::make_shared<Stmt::ConstForInfo>(*st.const_for);
      Shift(cf->parent_variant_symbol);
      st.const_for = std::move(cf);
    }
    if (st.expr) {
      Walk(*st.expr);
    }
    if (st.condition) {
      Walk(*st.condition);
    }
    if (st.place) {
      Walk(*st.place);
    }
    for (auto& sub : st.statements) {
      if (sub) {
        Walk(*sub);
      }
    }
    if (st.body) {
      Walk(*st.body);
    }
    if (st.otherwise) {
      Walk(*st.otherwise);
    }
    if (st.init) {
      Walk(*st.init);
    }
    if (st.increment) {
      Walk(*st.increment);
    }
  }
  int32_t old_base_;
  int64_t old_end_;
  int32_t new_base_;
};
}  // namespace

std::unique_ptr<Function> CloneFunctionForBody(const Function& f) {
  auto out = std::make_unique<Function>();
  out->name = f.name;
  out->link_name = f.link_name;
  out->annotations = f.annotations;
  out->user_annotations = f.user_annotations;
  out->inline_hint = f.inline_hint;
  out->destructor_target = f.destructor_target;
  out->borrow_from = f.borrow_from;
  out->borrow_from_fields = f.borrow_from_fields;
  out->borrow_field = f.borrow_field;
  out->borrow_carried = f.borrow_carried;
  out->c_variadic = f.c_variadic;
  out->abi = f.abi;
  out->dyn_slot = f.dyn_slot;
  out->borrow_source = f.borrow_source;
  out->borrow_from_more = f.borrow_from_more;
  out->borrow_sources_more = f.borrow_sources_more;
  out->receiver_view_span = f.receiver_view_span;
  out->receiver_view_entries = f.receiver_view_entries;
  out->exported_receiver_view = f.exported_receiver_view;
  out->inferred_receiver_view = f.inferred_receiver_view;
  out->span = f.span;
  out->public_symbol = f.public_symbol;
  out->receiver = f.receiver;
  out->linear_consumer = f.linear_consumer;
  out->fresh_loan = f.fresh_loan;
  out->carried_view = f.carried_view;
  out->foreign_symbol = f.foreign_symbol;
  out->foreign_table = f.foreign_table;
  out->reflect_slot = f.reflect_slot;
  out->contract_slot = f.contract_slot;
  out->store_into = f.store_into;
  out->store_result = f.store_result;
  out->scoped_spawn = f.scoped_spawn;
  out->scope_entry = f.scope_entry;
  out->scope_body = f.scope_body;
  out->unsafe_function = f.unsafe_function;
  out->const_fn = f.const_fn;
  out->const_ready = f.const_ready;
  out->package_only = f.package_only;
  out->target_features = f.target_features;
  out->inherited_target_features = f.inherited_target_features;
  out->c_abi = f.c_abi;
  out->never_result = f.never_result;
  out->instance = f.instance;
  out->async_function = f.async_function;
  out->generics = f.generics;
  out->owner_bounds = f.owner_bounds;
  out->owner_bounds_span = f.owner_bounds_span;
  out->owner_generics = f.owner_generics;
  out->method_type = f.method_type;
  out->conformance_statement = f.conformance_statement;
  out->also_implements = f.also_implements;
  out->receiver_path = f.receiver_path;
  out->conformance_qualifier = f.conformance_qualifier;
  out->bound_interface = f.bound_interface;
  out->dyn_interface = f.dyn_interface;
  out->async_op = f.async_op;
  out->async_poll = f.async_poll;
  out->async_body = f.async_body;
  out->bound_arguments = f.bound_arguments;
  out->result = f.result;
  out->parameters = f.parameters;
  out->replaces_parameters = f.replaces_parameters;
  out->replacement_spans = f.replacement_spans;
  out->replacement_calls = f.replacement_calls;
  out->lazy_body = f.lazy_body;
  out->body_portable = f.body_portable;
  out->summary_skipped = f.summary_skipped;
  out->target_conditions = f.target_conditions;
  out->poisoned = f.poisoned;
  out->sealed_builtin = f.sealed_builtin;
  out->builtin = f.builtin;
  out->builtin_slot = f.builtin_slot;
  out->default_body_template = f.default_body_template;
  out->default_needs_record = f.default_needs_record;
  out->default_needs_enum = f.default_needs_enum;
  out->has_default_body = f.has_default_body;
  out->default_template = f.default_template;
  out->placeholder = f.placeholder;
  out->partial_body = f.partial_body;
  out->expression_body = f.expression_body;
  out->infer_closure_result = f.infer_closure_result;
  out->closure = f.closure;
  out->closure_outer = f.closure_outer;
  out->closure_moves = f.closure_moves;
  out->closure_captures = f.closure_captures;
  out->closure_scanned = f.closure_scanned;
  out->closure_rewritten = f.closure_rewritten;
  out->receiver_view_written = f.receiver_view_written;
  out->partial_moves = f.partial_moves;
  out->doc = f.doc;
  out->test = f.test;
  out->test_serial = f.test_serial;
  out->bench = f.bench;
  out->panic_hook = f.panic_hook;
  out->test_name = f.test_name;
  out->test_panics = f.test_panics;
  out->test_tags = f.test_tags;
  if (f.body) {
    out->body = clone_editor_body(*f.body);
  }
  return out;
}

void CommitFunctionDraft(Function& orig, Function& draft, int32_t old_base,
                         int32_t next_local_symbol, int& next_id) {
  orig.body = std::move(draft.body);
  orig.parameters = std::move(draft.parameters);
  orig.result = std::move(draft.result);
  orig.partial_moves = std::move(draft.partial_moves);
  orig.default_needs_record = draft.default_needs_record;
  orig.default_needs_enum = draft.default_needs_enum;
  for (size_t gi = 0; gi < orig.generics.size() && gi < draft.generics.size();
       ++gi) {
    orig.generics[gi].requires_value = draft.generics[gi].requires_value;
  }

  const int32_t allocated = (old_base >= 0 && next_local_symbol > old_base)
                                ? (next_local_symbol - old_base)
                                : 0;
  if (allocated > 0 && next_id <= INT32_MAX - allocated) {
    SymbolRemapper(old_base, allocated, next_id).Apply(orig);
    next_id += allocated;
  }
}
void ApplyWorkerState(Program& program, Unit& unit, const WorkerOutcome& out) {
  const auto add_sat = [](size_t& dst, size_t delta) {
    dst = delta > SIZE_MAX - dst ? SIZE_MAX : dst + delta;
  };
  add_sat(program.alias_result_positions, out.delta_alias_result_positions);
  add_sat(program.root_result_positions, out.delta_root_result_positions);
  add_sat(program.std_result_positions, out.delta_std_result_positions);
  if (!unit.shipped_std) {
    add_sat(unit.package_result_positions, out.delta_alias_result_positions);
  }
  if (out.has_const_for) {
    program.has_const_for = true;
  }
  if (out.reclaim_failed) {
    program.reclaim_failed = true;
  }
  if (out.snapshot_reclaim_failed) {
    program.snapshot_reclaim_failed = true;
  }
  for (const Structure* st : out.touched_non_root_structs) {
    if (st) {
      const_cast<Structure*>(st)->non_root_used = true;
    }
  }
  for (const Enumeration* en : out.touched_non_root_enums) {
    if (en) {
      const_cast<Enumeration*>(en)->non_root_used = true;
    }
  }
}

}  // namespace Agni
