#include "cache/snapshot/model_writer.h"

#include <cstddef>
#include <cstdint>

#include "cache/snapshot/binary.h"
#include "model/Function.hpp"

namespace Agni::snapshot_internal {

void AstWriter::WriteReceiverView(const ReceiverView& rv) {
  w.WriteBool(rv.active);
  w.WriteVarUint(rv.entries.size());
  for (const auto& e : rv.entries) {
    w.WriteVarUint(e.field_names.size());
    for (const auto& fn : e.field_names) {
      w.WriteString(fn);
    }
    w.WriteVarUint(e.field_indices.size());
    for (const size_t fi : e.field_indices) {
      w.WriteVarUint(fi);
    }
    w.WriteBool(e.exclusive);
    w.WriteSpan(e.span);
  }
}

void AstWriter::WriteFunction(const Function& f, bool as_poll) {
  // G5.0: an `async fn` carries its operation type (by name: it lives in
  // `closure_environments`) and its poll inline; any other async wiring is
  // unencodable.
  const bool wired =
      f.async_function && f.async_op && f.async_poll && !f.async_body;
  if (as_poll
          ? (!f.async_body || f.async_function || f.async_op || f.async_poll)
          : (f.async_function ? !wired
                              : (f.async_op || f.async_poll || f.async_body))) {
    ok = false;
    return;
  }
  w.WriteString(f.name);
  w.WriteString(f.link_name);
  WriteBuiltinAnns(f.annotations);
  WriteUserAnns(f.user_annotations);
  w.WriteString(f.inline_hint);
  w.WriteString(f.destructor_target);
  w.WriteString(f.borrow_from);
  w.WriteVarUint(f.borrow_from_fields.size());
  for (const auto& s : f.borrow_from_fields) {
    w.WriteString(s);
  }
  w.WriteVarUint(f.borrow_field.size());
  for (const size_t x : f.borrow_field) {
    w.WriteVarUint(x);
  }
  w.WriteU8(static_cast<uint8_t>(f.abi));
  w.WriteVarInt(f.dyn_slot);
  w.WriteBool(f.borrow_source.has_value());
  if (f.borrow_source) {
    w.WriteVarUint(*f.borrow_source);
  }
  w.WriteVarUint(f.borrow_from_more.size());
  for (const auto& s : f.borrow_from_more) {
    w.WriteString(s);
  }
  w.WriteBool(f.borrow_sources_more != nullptr);
  if (f.borrow_sources_more) {
    w.WriteVarUint(f.borrow_sources_more->size());
    for (const size_t x : *f.borrow_sources_more) {
      w.WriteVarUint(x);
    }
  }
  w.WriteSpan(f.receiver_view_span);
  w.WriteVarUint(f.receiver_view_entries.size());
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
  // Bit 9 retired. Reflection roles are rebound from source annotations.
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
  WriteStorePlan(f.store_into);
  w.WriteVarUint(f.target_features.size());
  for (const auto& s : f.target_features) {
    w.WriteString(s);
  }
  w.WriteVarUint(f.inherited_target_features.size());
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
  w.WriteVarUint(f.also_implements.size());
  for (const size_t x : f.also_implements) {
    w.WriteVarUint(x);
  }
  WriteOptType(f.receiver_path);
  WriteOptType(f.conformance_qualifier);
  WriteIfaceRef(f.bound_interface);
  WriteIfaceRef(f.dyn_interface);
  WriteFnRef(f.default_template);
  w.WriteBool(f.bound_arguments != nullptr);
  if (f.bound_arguments) {
    w.WriteVarUint(f.bound_arguments->size());
    for (const auto& t : *f.bound_arguments) {
      WriteType(t);
    }
  }
  WriteType(f.result);
  w.WriteVarUint(f.parameters.size());
  for (const auto& p : f.parameters) {
    w.WriteString(p.name);
    WriteType(p.type);
    w.WriteSpan(p.span);
    w.WriteBool(p.mutable_binding);
    w.LocalSym(p.symbol);
    w.WriteBool(p.raw_address);
    w.WriteBool(p.params);
    w.WriteBool(p.pinning);
  }
  w.WriteVarUint(f.replaces_parameters.size());
  for (const bool bit : f.replaces_parameters) {
    w.WriteBool(bit);
  }
  w.WriteVarUint(f.replacement_spans.size());
  for (const auto& sp : f.replacement_spans) {
    w.WriteSpan(sp);
  }
  w.WriteVarUint(f.replacement_calls.size());
  for (const auto& rc : f.replacement_calls) {
    w.WriteString(rc.callee);
    w.WriteVarUint(rc.callee_parameter);
    w.WriteVarUint(rc.parameter);
    w.WriteSpan(rc.span);
  }
  WriteOptStmt(f.body.get());
  w.WriteSpan(f.lazy_body);
  WriteTargetPreds(f.target_conditions);
  w.WriteVarUint(f.closure_outer.size());
  for (const auto& s : f.closure_outer) {
    w.WriteString(s);
  }
  w.WriteVarUint(f.closure_moves.size());
  for (const auto& s : f.closure_moves) {
    w.WriteString(s);
  }
  w.WriteVarUint(f.closure_captures.size());
  for (const auto& cap : f.closure_captures) {
    w.WriteString(cap.name);
    uint8_t cflags = 0;
    if (cap.assigned) {
      cflags |= (1u << 0);
    }
    if (cap.receiver) {
      cflags |= (1u << 1);
    }
    if (cap.called) {
      cflags |= (1u << 2);
    }
    if (cap.by_copy) {
      cflags |= (1u << 3);
    }
    if (cap.written_through) {
      cflags |= (1u << 4);
    }
    if (cap.moved) {
      cflags |= (1u << 5);
    }
    if (cap.consumed) {
      cflags |= (1u << 6);
    }
    w.WriteU8(cflags);
    w.WriteU8(cap.reborrow);
    w.WriteVarUint(cap.methods.size());
    for (const auto& m : cap.methods) {
      w.WriteString(m);
    }
    w.WriteVarUint(cap.passed.size());
    for (const auto& [cn, ci] : cap.passed) {
      w.WriteString(cn);
      w.WriteVarUint(ci);
    }
  }
  w.WriteVarUint(f.partial_moves.size());
  for (const auto& [sym, path] : f.partial_moves) {
    w.WriteVarInt(sym);
    w.WriteVarUint(path.size());
    for (const size_t x : path) {
      w.WriteVarUint(x);
    }
  }
  w.WriteSpan(f.doc);
  w.WriteString(f.test_name);
  w.WriteString(f.test_panics);
  w.WriteVarUint(f.test_tags.size());
  for (const auto& s : f.test_tags) {
    w.WriteString(s);
  }
  if (f.async_function && !as_poll) {
    // G5.0: the operation type (laid out by the async transform) and its poll.
    WriteStructRef(f.async_op);
    WriteFunction(*f.async_poll, true);
  }
}

}  // namespace Agni::snapshot_internal
