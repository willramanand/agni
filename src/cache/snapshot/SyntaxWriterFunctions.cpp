#include "cache/snapshot/SyntaxWriterInternal.hpp"

#include <cstddef>
#include <cstdint>

#include "model/Function.hpp"

namespace Agni::syntax_codec_internal {

void AstEncoder::WriteReceiverView(const ReceiverView& rv) {
  w.WriteBool(rv.active);
  w.VecSize(rv.entries.size());
  for (const auto& e : rv.entries) {
    w.VecSize(e.field_names.size());
    for (const auto& fn : e.field_names) {
      w.WriteString(fn);
    }
    w.VecSize(e.field_indices.size());
    for (const size_t fi : e.field_indices) {
      w.WriteVarUint(fi);
    }
    w.WriteBool(e.exclusive);
    w.WriteSpan(e.span);
  }
}

void AstEncoder::WriteFunction(const Function& f) {
  w.WriteString(f.name);
  w.WriteString(f.link_name);
  WriteBuiltinAnns(f.annotations);
  WriteUserAnns(f.user_annotations);
  w.WriteString(f.inline_hint);
  w.WriteString(f.destructor_target);
  w.WriteString(f.borrow_from);
  w.VecSize(f.borrow_from_fields.size());
  for (const auto& s : f.borrow_from_fields) {
    w.WriteString(s);
  }
  w.VecSize(f.borrow_field.size());
  for (const size_t x : f.borrow_field) {
    w.WriteVarUint(x);
  }
  w.WriteU8(static_cast<uint8_t>(f.abi));
  w.WriteVarInt(f.dyn_slot);
  w.WriteBool(f.borrow_source.has_value());
  if (f.borrow_source) {
    w.WriteVarUint(*f.borrow_source);
  }
  w.VecSize(f.borrow_from_more.size());
  for (const auto& s : f.borrow_from_more) {
    w.WriteString(s);
  }
  w.WriteBool(f.borrow_sources_more != nullptr);
  if (f.borrow_sources_more) {
    w.VecSize(f.borrow_sources_more->size());
    for (const size_t x : *f.borrow_sources_more) {
      w.WriteVarUint(x);
    }
  }
  w.WriteSpan(f.receiver_view_span);
  w.VecSize(f.receiver_view_entries.size());
  for (const auto& s : f.receiver_view_entries) {
    w.WriteString(s);
  }
  WriteReceiverView(f.exported_receiver_view);
  WriteReceiverView(f.inferred_receiver_view);
  w.WriteSpan(f.span);

  uint64_t flags = 0;
  auto set_bit = [&](unsigned bit, bool v) {
    if (v) {
      flags |= (uint64_t{1} << bit);
    }
  };
  set_bit(0, f.borrow_carried);
  set_bit(1, f.c_variadic);
  set_bit(2, f.public_symbol);
  set_bit(3, f.receiver);
  set_bit(4, f.linear_consumer);
  set_bit(5, f.fresh_loan);
  set_bit(6, f.carried_view);
  set_bit(7, f.foreign_symbol);
  set_bit(8, f.foreign_table);
  set_bit(10, f.store_result);
  set_bit(11, f.scoped_spawn);
  set_bit(12, f.scope_entry);
  set_bit(13, f.scope_body);
  set_bit(14, f.unsafe_function);
  set_bit(15, f.const_fn);
  set_bit(16, f.const_ready);
  set_bit(17, f.package_only);
  set_bit(18, f.never_result);
  set_bit(19, f.instance);
  set_bit(20, f.body_portable);
  set_bit(21, f.summary_skipped);
  set_bit(22, f.poisoned);
  set_bit(23, f.sealed_builtin);
  set_bit(24, f.builtin);
  set_bit(25, f.default_body_template);
  set_bit(26, f.default_needs_record);
  set_bit(27, f.default_needs_enum);
  set_bit(28, f.has_default_body);
  set_bit(29, f.placeholder);
  set_bit(30, f.partial_body);
  set_bit(31, f.expression_body);
  set_bit(32, f.closure);
  set_bit(33, f.closure_scanned);
  set_bit(34, f.closure_rewritten);
  set_bit(35, f.receiver_view_written);
  set_bit(36, f.test);
  set_bit(37, f.test_serial);
  set_bit(38, f.bench);
  set_bit(39, f.panic_hook);
  set_bit(40, f.async_function);
  set_bit(42, f.infer_closure_result);
  w.WriteVarUint(flags);
  w.WriteU8(static_cast<uint8_t>(f.c_abi));
  w.WriteU8(f.reflect_slot);
  w.WriteU8(f.builtin_slot);

  w.VecSize(f.target_features.size());
  for (const auto& s : f.target_features) {
    w.WriteString(s);
  }
  w.VecSize(f.inherited_target_features.size());
  for (const auto& s : f.inherited_target_features) {
    w.WriteString(s);
  }
  WriteGenericParams(f.generics);
  WriteGenericParams(f.owner_bounds);
  w.WriteSpan(f.owner_bounds_span);
  w.WriteVarUint(f.owner_generics);
  WriteOptType(f.method_type);
  w.WriteBool(f.conformance_statement.has_value());
  if (f.conformance_statement) {
    w.WriteVarUint(*f.conformance_statement);
  }
  w.VecSize(f.also_implements.size());
  for (const size_t x : f.also_implements) {
    w.WriteVarUint(x);
  }
  WriteOptType(f.receiver_path);
  WriteOptType(f.conformance_qualifier);
  w.WriteBool(f.bound_arguments != nullptr);
  if (f.bound_arguments) {
    w.VecSize(f.bound_arguments->size());
    for (const auto& t : *f.bound_arguments) {
      WriteType(t);
    }
  }
  WriteType(f.result);
  w.VecSize(f.parameters.size());
  for (const auto& p : f.parameters) {
    w.WriteString(p.name);
    WriteType(p.type);
    w.WriteSpan(p.span);
    w.WriteBool(p.mutable_binding);
    w.WriteVarInt(p.symbol);
    w.WriteBool(p.raw_address);
    w.WriteBool(p.params);
    w.WriteBool(p.pinning);
  }
  w.VecSize(f.replaces_parameters.size());
  for (const bool rv : f.replaces_parameters) {
    w.WriteBool(rv);
  }
  w.VecSize(f.replacement_spans.size());
  for (const auto& sp : f.replacement_spans) {
    w.WriteSpan(sp);
  }
  w.VecSize(f.replacement_calls.size());
  for (const auto& rc : f.replacement_calls) {
    w.WriteString(rc.callee);
    w.WriteVarUint(rc.callee_parameter);
    w.WriteVarUint(rc.parameter);
    w.WriteSpan(rc.span);
  }
  WriteOptStmt(f.body.get());
  w.WriteSpan(f.lazy_body);
  WriteTargetPreds(f.target_conditions);
  w.VecSize(f.closure_outer.size());
  for (const auto& s : f.closure_outer) {
    w.WriteString(s);
  }
  w.VecSize(f.closure_moves.size());
  for (const auto& s : f.closure_moves) {
    w.WriteString(s);
  }
  w.VecSize(f.closure_captures.size());
  for (const auto& c : f.closure_captures) {
    w.WriteString(c.name);
    uint8_t cbits = 0;
    if (c.assigned) {
      cbits |= (1u << 0);
    }
    if (c.receiver) {
      cbits |= (1u << 1);
    }
    if (c.called) {
      cbits |= (1u << 2);
    }
    if (c.by_copy) {
      cbits |= (1u << 3);
    }
    if (c.written_through) {
      cbits |= (1u << 4);
    }
    if (c.moved) {
      cbits |= (1u << 5);
    }
    if (c.consumed) {
      cbits |= (1u << 6);
    }
    w.WriteU8(cbits);
    w.WriteU8(c.reborrow);
    w.VecSize(c.methods.size());
    for (const auto& m : c.methods) {
      w.WriteString(m);
    }
    w.VecSize(c.passed.size());
    for (const auto& pr : c.passed) {
      w.WriteString(pr.first);
      w.WriteVarUint(pr.second);
    }
  }
  w.VecSize(f.partial_moves.size());
  for (const auto& pm : f.partial_moves) {
    w.WriteVarInt(pm.first);
    w.VecSize(pm.second.size());
    for (const size_t x : pm.second) {
      w.WriteVarUint(x);
    }
  }
  w.WriteSpan(f.doc);
  w.WriteString(f.test_name);
  w.WriteString(f.test_panics);
  w.VecSize(f.test_tags.size());
  for (const auto& t : f.test_tags) {
    w.WriteString(t);
  }
}

}  // namespace Agni::syntax_codec_internal
