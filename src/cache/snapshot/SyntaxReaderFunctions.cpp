#include "cache/snapshot/SyntaxReaderInternal.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "cache/snapshot/syntax_codec.h"
#include "language/BuiltinRoles.hpp"
#include "language/LangItems.hpp"
#include "model/Function.hpp"
#include "model/Type.hpp"

namespace Agni::syntax_codec_internal {

void AstDecoder::ReadReceiverView(ReceiverView& rv) {
  rv.active = r.ReadBool();
  const size_t n = r.Count(kAstCodecMaxVecItems, 3);
  if (r.failed_) {
    return;
  }
  rv.entries.resize(n);
  for (size_t i = 0; i < n; ++i) {
    auto& e = rv.entries[i];
    const size_t fnn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.field_names.resize(fnn);
    for (size_t j = 0; j < fnn; ++j) {
      e.field_names[j] = r.ReadString();
    }
    const size_t fin = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.field_indices.resize(fin);
    for (size_t j = 0; j < fin; ++j) {
      e.field_indices[j] = static_cast<size_t>(r.ReadVarUint());
    }
    e.exclusive = r.ReadBool();
    e.span = r.ReadSpan();
  }
}

void AstDecoder::ReadFunction(Function& f) {
  f.name = r.ReadString();
  f.link_name = r.ReadString();
  ReadBuiltinAnns(f.annotations);
  ReadUserAnns(f.user_annotations);
  f.inline_hint = r.ReadString();
  f.destructor_target = r.ReadString();
  f.borrow_from = r.ReadString();
  const size_t bffn = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  f.borrow_from_fields.resize(bffn);
  for (size_t i = 0; i < bffn; ++i) {
    f.borrow_from_fields[i] = r.ReadString();
  }
  const size_t bfn = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  f.borrow_field.resize(bfn);
  for (size_t i = 0; i < bfn; ++i) {
    f.borrow_field[i] = static_cast<size_t>(r.ReadVarUint());
  }
  const uint8_t abi_raw = r.ReadU8();
  if (r.failed_ || abi_raw > static_cast<uint8_t>(Agni::Abi::VectorCall)) {
    r.Fail();
    return;
  }
  f.abi = static_cast<Agni::Abi>(abi_raw);
  f.dyn_slot = static_cast<int>(r.ReadVarInt());
  if (r.ReadBool()) {
    f.borrow_source = static_cast<size_t>(r.ReadVarUint());
  }
  const size_t bfmn = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  f.borrow_from_more.resize(bfmn);
  for (size_t i = 0; i < bfmn; ++i) {
    f.borrow_from_more[i] = r.ReadString();
  }
  if (r.ReadBool()) {
    const size_t bsmn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    auto bsm = std::make_shared<std::vector<size_t>>(bsmn);
    for (size_t i = 0; i < bsmn; ++i) {
      (*bsm)[i] = static_cast<size_t>(r.ReadVarUint());
    }
    f.borrow_sources_more = std::move(bsm);
  }
  f.receiver_view_span = r.ReadSpan();
  const size_t rven = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  f.receiver_view_entries.resize(rven);
  for (size_t i = 0; i < rven; ++i) {
    f.receiver_view_entries[i] = r.ReadString();
  }
  ReadReceiverView(f.exported_receiver_view);
  ReadReceiverView(f.inferred_receiver_view);
  f.span = r.ReadSpan();

  const uint64_t flags = r.ReadVarUint();
  auto get_bit = [&](unsigned bit) noexcept {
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

  const uint8_t cabi_raw = r.ReadU8();
  if (r.failed_ || cabi_raw > static_cast<uint8_t>(Function::CAbi::Local)) {
    r.Fail();
    return;
  }
  f.c_abi = static_cast<Function::CAbi>(cabi_raw);
  f.reflect_slot = r.ReadU8();
  f.builtin_slot = r.ReadU8();
  if (r.failed_ || f.reflect_slot > k_ReflectItems.size() ||
      f.builtin_slot > k_BuiltinRoles.size()) {
    r.Fail();
    return;
  }

  const size_t tfn = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  f.target_features.resize(tfn);
  for (size_t i = 0; i < tfn; ++i) {
    f.target_features[i] = r.ReadString();
  }
  const size_t itfn = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  f.inherited_target_features.resize(itfn);
  for (size_t i = 0; i < itfn; ++i) {
    f.inherited_target_features[i] = r.ReadString();
  }
  ReadGenericParams(f.generics);
  ReadGenericParams(f.owner_bounds);
  f.owner_bounds_span = r.ReadSpan();
  f.owner_generics = static_cast<size_t>(r.ReadVarUint());
  ReadOptType(f.method_type);
  if (r.ReadBool()) {
    f.conformance_statement = static_cast<size_t>(r.ReadVarUint());
  }
  const size_t ain = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  f.also_implements.resize(ain);
  for (size_t i = 0; i < ain; ++i) {
    f.also_implements[i] = static_cast<size_t>(r.ReadVarUint());
  }
  ReadOptType(f.receiver_path);
  ReadOptType(f.conformance_qualifier);
  if (r.ReadBool()) {
    const size_t ban = r.Count(kAstCodecMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    auto ba = std::make_shared<std::vector<Type>>(ban);
    for (size_t i = 0; i < ban; ++i) {
      ReadType((*ba)[i]);
      if (r.failed_) {
        return;
      }
    }
    f.bound_arguments = std::move(ba);
  }
  ReadType(f.result);
  const size_t pn = r.Count(kAstCodecMaxVecItems, 6);
  if (r.failed_) {
    return;
  }
  f.parameters.resize(pn);
  for (size_t i = 0; i < pn; ++i) {
    auto& p = f.parameters[i];
    p.name = r.ReadString();
    ReadType(p.type);
    p.span = r.ReadSpan();
    p.mutable_binding = r.ReadBool();
    p.symbol = static_cast<int>(r.ReadVarInt());
    p.raw_address = r.ReadBool();
    p.params = r.ReadBool();
    p.pinning = r.ReadBool();
    if (r.failed_) {
      return;
    }
  }
  const size_t rpn = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  f.replaces_parameters.resize(rpn);
  for (size_t i = 0; i < rpn; ++i) {
    f.replaces_parameters[i] = r.ReadBool();
  }
  const size_t rsn = r.Count(kAstCodecMaxVecItems, 2);
  if (r.failed_) {
    return;
  }
  f.replacement_spans.resize(rsn);
  for (size_t i = 0; i < rsn; ++i) {
    f.replacement_spans[i] = r.ReadSpan();
  }
  const size_t rcn = r.Count(kAstCodecMaxVecItems, 5);
  if (r.failed_) {
    return;
  }
  f.replacement_calls.resize(rcn);
  for (size_t i = 0; i < rcn; ++i) {
    f.replacement_calls[i].callee = r.ReadString();
    f.replacement_calls[i].callee_parameter =
        static_cast<size_t>(r.ReadVarUint());
    f.replacement_calls[i].parameter = static_cast<size_t>(r.ReadVarUint());
    f.replacement_calls[i].span = r.ReadSpan();
  }
  f.body = ReadOptStmt();
  f.lazy_body = r.ReadSpan();
  ReadTargetPreds(f.target_conditions);
  const size_t con = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  f.closure_outer.resize(con);
  for (size_t i = 0; i < con; ++i) {
    f.closure_outer[i] = r.ReadString();
  }
  const size_t cmn = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  f.closure_moves.resize(cmn);
  for (size_t i = 0; i < cmn; ++i) {
    f.closure_moves[i] = r.ReadString();
  }
  const size_t ccn = r.Count(kAstCodecMaxVecItems, 4);
  if (r.failed_) {
    return;
  }
  f.closure_captures.resize(ccn);
  for (size_t i = 0; i < ccn; ++i) {
    auto& c = f.closure_captures[i];
    c.name = r.ReadString();
    const uint8_t cbits = r.ReadU8();
    c.assigned = (cbits & (1u << 0)) != 0;
    c.receiver = (cbits & (1u << 1)) != 0;
    c.called = (cbits & (1u << 2)) != 0;
    c.by_copy = (cbits & (1u << 3)) != 0;
    c.written_through = (cbits & (1u << 4)) != 0;
    c.moved = (cbits & (1u << 5)) != 0;
    c.consumed = (cbits & (1u << 6)) != 0;
    c.reborrow = r.ReadU8();
    const size_t mn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    c.methods.resize(mn);
    for (size_t j = 0; j < mn; ++j) {
      c.methods[j] = r.ReadString();
    }
    const size_t psn = r.Count(kAstCodecMaxVecItems, 2);
    if (r.failed_) {
      return;
    }
    c.passed.resize(psn);
    for (size_t j = 0; j < psn; ++j) {
      c.passed[j].first = r.ReadString();
      c.passed[j].second = static_cast<size_t>(r.ReadVarUint());
    }
  }
  const size_t pmn = r.Count(kAstCodecMaxVecItems, 2);
  if (r.failed_) {
    return;
  }
  f.partial_moves.resize(pmn);
  for (size_t i = 0; i < pmn; ++i) {
    f.partial_moves[i].first = static_cast<int>(r.ReadVarInt());
    const size_t idxn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    f.partial_moves[i].second.resize(idxn);
    for (size_t j = 0; j < idxn; ++j) {
      f.partial_moves[i].second[j] = static_cast<size_t>(r.ReadVarUint());
    }
  }
  f.doc = r.ReadSpan();
  f.test_name = r.ReadString();
  f.test_panics = r.ReadString();
  const size_t ttn = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  f.test_tags.resize(ttn);
  for (size_t i = 0; i < ttn; ++i) {
    f.test_tags[i] = r.ReadString();
  }
}

}  // namespace Agni::syntax_codec_internal
