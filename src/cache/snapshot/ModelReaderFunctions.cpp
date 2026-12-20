#include "cache/snapshot/model_reader.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "cache/snapshot/binary.h"
#include "cache/snapshot/format.h"
#include "cache/snapshot/references.h"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/StorePlan.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"
#include "target.hpp"

namespace Agni::snapshot_internal {

void AstReader::ReadReceiverView(ReceiverView& rv) {
  rv.active = r.ReadBool();
  const size_t n = r.Count(kMaxVecItems, 3);
  if (r.failed_) {
    return;
  }
  rv.entries.resize(n);
  for (size_t i = 0; i < n; ++i) {
    auto& e = rv.entries[i];
    const size_t fn = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.field_names.resize(fn);
    for (size_t j = 0; j < fn; ++j) {
      e.field_names[j] = r.ReadString();
    }
    const size_t fi = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.field_indices.resize(fi);
    for (size_t j = 0; j < fi; ++j) {
      e.field_indices[j] = static_cast<size_t>(r.ReadVarUint());
    }
    e.exclusive = r.ReadBool();
    e.span = r.ReadSpan();
  }
}

void AstReader::ReadFunction(Function& f, bool as_poll) {
  f.name = r.ReadString();
  f.link_name = r.ReadString();
  ReadBuiltinAnns(f.annotations);
  ReadUserAnns(f.user_annotations);
  f.inline_hint = r.ReadString();
  f.destructor_target = r.ReadString();
  f.borrow_from = r.ReadString();
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.borrow_from_fields.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.borrow_from_fields[i] = r.ReadString();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.borrow_field.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.borrow_field[i] = static_cast<size_t>(r.ReadVarUint());
    }
  }
  const uint8_t abi = r.ReadU8();
  if (abi > static_cast<uint8_t>(Agni::Abi::VectorCall)) {
    r.Fail();
    return;
  }
  f.abi = static_cast<Agni::Abi>(abi);
  f.dyn_slot = static_cast<int>(r.ReadVarInt());
  if (r.ReadBool()) {
    f.borrow_source = static_cast<size_t>(r.ReadVarUint());
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.borrow_from_more.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.borrow_from_more[i] = r.ReadString();
    }
  }
  if (r.ReadBool()) {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    auto bsm = std::make_shared<std::vector<size_t>>();
    bsm->resize(n);
    for (size_t i = 0; i < n; ++i) {
      (*bsm)[i] = static_cast<size_t>(r.ReadVarUint());
    }
    f.borrow_sources_more = std::move(bsm);
  }
  f.receiver_view_span = r.ReadSpan();
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.receiver_view_entries.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.receiver_view_entries[i] = r.ReadString();
    }
  }
  ReadReceiverView(f.exported_receiver_view);
  ReadReceiverView(f.inferred_receiver_view);
  f.span = r.ReadSpan();
  const uint64_t flags = r.ReadVarUint();
  auto get_bit = [&](unsigned bit) {
    return (flags & (uint64_t{1} << bit)) != 0;
  };
  f.borrow_carried = get_bit(0);
  f.c_variadic = get_bit(1);
  f.public_symbol = get_bit(2);
  f.receiver = get_bit(3);
  f.linear_consumer = get_bit(4);
  f.fresh_loan = get_bit(5);
  f.carried_view = get_bit(6);
  f.foreign_symbol = get_bit(7);
  f.foreign_table = get_bit(8);
  // Ignore the former query bit (9), including in older snapshots.
  f.store_result = get_bit(10);
  f.scoped_spawn = get_bit(11);
  f.scope_entry = get_bit(12);
  f.scope_body = get_bit(13);
  f.unsafe_function = get_bit(14);
  f.const_fn = get_bit(15);
  f.const_ready = get_bit(16);
  f.package_only = get_bit(17);
  f.never_result = get_bit(18);
  f.instance = get_bit(19);
  f.body_portable = get_bit(20);
  f.summary_skipped = get_bit(21);
  f.poisoned = get_bit(22);
  f.sealed_builtin = get_bit(23);
  f.builtin = get_bit(24);
  f.default_body_template = get_bit(25);
  f.default_needs_record = get_bit(26);
  f.default_needs_enum = get_bit(27);
  f.has_default_body = get_bit(28);
  f.placeholder = get_bit(29);
  f.partial_body = get_bit(30);
  f.expression_body = get_bit(31);
  f.closure = get_bit(32);
  f.closure_scanned = get_bit(33);
  f.closure_rewritten = get_bit(34);
  f.receiver_view_written = get_bit(35);
  f.test = get_bit(36);
  f.test_serial = get_bit(37);
  f.bench = get_bit(38);
  f.panic_hook = get_bit(39);
  f.async_function = get_bit(40);
  f.infer_closure_result = get_bit(42);
  if ((as_poll && f.async_function) || get_bit(41)) {
    r.Fail();  // a poll is not an async fn; bit 41 (retired generator flag) is
               // never emitted
    return;
  }
  const uint8_t cabi = r.ReadU8();
  if (cabi > static_cast<uint8_t>(Function::CAbi::Local)) {
    r.Fail();
    return;
  }
  f.c_abi = static_cast<Function::CAbi>(cabi);
  f.store_into = ReadStorePlan();
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.target_features.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.target_features[i] = r.ReadString();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.inherited_target_features.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.inherited_target_features[i] = r.ReadString();
    }
  }
  ReadGenericParams(f.generics);
  ReadGenericParams(f.owner_bounds);
  f.owner_bounds_span = r.ReadSpan();
  f.owner_generics = static_cast<size_t>(r.ReadVarUint());
  ReadOptType(f.method_type);
  if (r.ReadBool()) {
    f.conformance_statement = static_cast<size_t>(r.ReadVarUint());
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.also_implements.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.also_implements[i] = static_cast<size_t>(r.ReadVarUint());
    }
  }
  ReadOptType(f.receiver_path);
  ReadOptType(f.conformance_qualifier);
  auto bi = ReadIfaceRef();
  auto di = ReadIfaceRef();
  auto dt = ReadFnRef();
  if (!bi.module_name.empty() || !di.module_name.empty() || dt.kind != 0) {
    if (fixups) {
      fixups->fn_ptrs.push_back(
          {&f, std::move(bi), std::move(di), std::move(dt)});
    } else {
      if (!bi.module_name.empty()) {
        f.bound_interface = ResolveIface(bi).second;
        if (!f.bound_interface) {
          r.Fail();
          return;
        }
      }
      if (!di.module_name.empty()) {
        f.dyn_interface = ResolveIface(di).second;
        if (!f.dyn_interface) {
          r.Fail();
          return;
        }
      }
      if (dt.kind != 0) {
        f.default_template = ResolveFn(dt);
        if (!f.default_template) {
          r.Fail();
          return;
        }
      }
    }
  }
  if (r.ReadBool()) {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    auto ba = std::make_shared<std::vector<Type>>();
    ba->resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadType((*ba)[i], false);
    }
    f.bound_arguments = std::move(ba);
  }
  ReadType(f.result, false);
  {
    const size_t n = r.Count(kMaxVecItems, 5);
    if (r.failed_) {
      return;
    }
    f.parameters.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& p = f.parameters[i];
      p.name = r.ReadString();
      ReadType(p.type, false);
      p.span = r.ReadSpan();
      p.mutable_binding = r.ReadBool();
      p.symbol = static_cast<int>(r.ReadVarInt());
      p.raw_address = r.ReadBool();
      p.params = r.ReadBool();
      p.pinning = r.ReadBool();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.replaces_parameters.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.replaces_parameters[i] = r.ReadBool();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 2);
    if (r.failed_) {
      return;
    }
    f.replacement_spans.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.replacement_spans[i] = r.ReadSpan();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 4);
    if (r.failed_) {
      return;
    }
    f.replacement_calls.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& rc = f.replacement_calls[i];
      rc.callee = r.ReadString();
      rc.callee_parameter = static_cast<size_t>(r.ReadVarUint());
      rc.parameter = static_cast<size_t>(r.ReadVarUint());
      rc.span = r.ReadSpan();
    }
  }
  f.body = ReadOptStmt();
  if (f.infer_closure_result &&
      (!f.closure || !f.expression_body || as_poll || f.async_function ||
       !f.body || f.body->kind != Stmt::Block || f.body->statements.empty())) {
    r.Fail();
    return;
  }
  f.lazy_body = r.ReadSpan();
  ReadTargetPreds(f.target_conditions);
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.closure_outer.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.closure_outer[i] = r.ReadString();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.closure_moves.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.closure_moves[i] = r.ReadString();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    f.closure_captures.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& cap = f.closure_captures[i];
      cap.name = r.ReadString();
      const uint8_t cflags = r.ReadU8();
      cap.assigned = (cflags & (1u << 0)) != 0;
      cap.receiver = (cflags & (1u << 1)) != 0;
      cap.called = (cflags & (1u << 2)) != 0;
      cap.by_copy = (cflags & (1u << 3)) != 0;
      cap.written_through = (cflags & (1u << 4)) != 0;
      cap.moved = (cflags & (1u << 5)) != 0;
      cap.consumed = (cflags & (1u << 6)) != 0;
      cap.reborrow = r.ReadU8();
      const size_t mn = r.Count(kMaxVecItems, 1);
      if (r.failed_) {
        return;
      }
      cap.methods.resize(mn);
      for (size_t j = 0; j < mn; ++j) {
        cap.methods[j] = r.ReadString();
      }
      const size_t pn = r.Count(kMaxVecItems, 2);
      if (r.failed_) {
        return;
      }
      cap.passed.resize(pn);
      for (size_t j = 0; j < pn; ++j) {
        cap.passed[j].first = r.ReadString();
        cap.passed[j].second = static_cast<size_t>(r.ReadVarUint());
      }
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 2);
    if (r.failed_) {
      return;
    }
    f.partial_moves.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.partial_moves[i].first = static_cast<int>(r.ReadVarInt());
      const size_t pn = r.Count(kMaxVecItems, 1);
      if (r.failed_) {
        return;
      }
      f.partial_moves[i].second.resize(pn);
      for (size_t j = 0; j < pn; ++j) {
        f.partial_moves[i].second[j] = static_cast<size_t>(r.ReadVarUint());
      }
    }
  }
  f.doc = r.ReadSpan();
  f.test_name = r.ReadString();
  f.test_panics = r.ReadString();
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.test_tags.resize(n);
    for (size_t i = 0; i < n; ++i) {
      f.test_tags[i] = r.ReadString();
    }
  }
  if (f.async_function && !as_poll) {
    // G5.0: the operation type (by name) + the inline poll; only unit blobs
    // carry module functions, so the pair always goes through the unit's
    // fixups.
    auto op = ReadStructRef();
    if (r.failed_ || op.env_name.empty() || !fixups) {
      r.Fail();
      return;
    }
    auto poll = std::make_unique<Function>();
    ReadFunction(*poll, true);
    if (r.failed_) {
      return;
    }
    // Lowering reads poll(self, cx) by position.
    if (poll->parameters.size() < 2u) {
      r.Fail();
      return;
    }
    fixups->async_fns.push_back({&f, std::move(op), std::move(poll)});
  }
}

}  // namespace Agni::snapshot_internal
