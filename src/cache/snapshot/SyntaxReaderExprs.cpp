#include "cache/snapshot/SyntaxReaderInternal.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "cache/snapshot/syntax_codec.h"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Type.hpp"

namespace Agni::syntax_codec_internal {

AstPtr<Expr> AstDecoder::ReadOptExpr() {
  if (!r.ReadBool() || r.failed_) {
    return nullptr;
  }
  auto e = make_expr<Expr>();
  ReadExpr(*e);
  return e;
}

AstPtr<Stmt> AstDecoder::ReadOptStmt() {
  if (!r.ReadBool() || r.failed_) {
    return nullptr;
  }
  auto s = make_stmt<Stmt>();
  ReadStmt(*s);
  return s;
}

void AstDecoder::ReadMatchPattern(MatchPattern& p) {
  const CodecReader::DepthGuard dg(r);
  if (!dg.ok || !r.CountNode()) {
    return;
  }
  const uint8_t kind_raw = r.ReadU8();
  if (r.failed_ ||
      kind_raw > static_cast<uint8_t>(MatchPattern::Kind::Variant)) {
    r.Fail();
    return;
  }
  p.kind = static_cast<MatchPattern::Kind>(kind_raw);
  p.span = r.ReadSpan();
  p.name = r.ReadString();
  ReadOptType(p.struct_type);
  const size_t en = r.Count(kAstCodecMaxVecItems, 4);
  if (r.failed_) {
    return;
  }
  p.entries.resize(en);
  for (size_t i = 0; i < en; ++i) {
    p.entries[i].key = r.ReadString();
    p.entries[i].span = r.ReadSpan();
    if (r.ReadBool()) {
      p.entries[i].sub = std::make_shared<MatchPattern>();
      ReadMatchPattern(*p.entries[i].sub);
    }
  }
  const size_t vn = r.Count(kAstCodecMaxVecItems, 4);
  if (r.failed_) {
    return;
  }
  p.values.resize(vn);
  for (size_t i = 0; i < vn; ++i) {
    p.values[i].low = ReadOptExpr();
    p.values[i].high = ReadOptExpr();
    p.values[i].span = r.ReadSpan();
    p.values[i].exclusive = r.ReadBool();
  }
  p.bool_val = r.ReadBool();
  p.arity = static_cast<size_t>(r.ReadVarUint());
  p.rest = r.ReadBool();
}

void AstDecoder::ReadMatchArm(MatchArm& arm) {
  const CodecReader::DepthGuard dg(r);
  if (!dg.ok || !r.CountNode()) {
    return;
  }
  r.arm_by_id_.push_back(&arm);
  arm.span = r.ReadSpan();
  arm.variant = r.ReadString();
  const size_t fn = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  arm.fields.resize(fn);
  for (size_t i = 0; i < fn; ++i) {
    arm.fields[i] = r.ReadString();
  }
  const size_t bn = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  arm.bindings.resize(bn);
  for (size_t i = 0; i < bn; ++i) {
    arm.bindings[i] = r.ReadString();
  }
  const size_t fin = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  arm.field_indices.resize(fin);
  for (size_t i = 0; i < fin; ++i) {
    arm.field_indices[i] = static_cast<size_t>(r.ReadVarUint());
  }
  const size_t sn = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  arm.symbols.resize(sn);
  for (size_t i = 0; i < sn; ++i) {
    arm.symbols[i] = static_cast<int>(r.ReadVarInt());
  }
  const size_t tn = r.Count(kAstCodecMaxVecItems, 3);
  if (r.failed_) {
    return;
  }
  arm.types.resize(tn);
  for (size_t i = 0; i < tn; ++i) {
    ReadType(arm.types[i]);
  }
  arm.variant_index = static_cast<size_t>(r.ReadVarUint());
  const uint8_t flags = r.ReadU8();
  arm.wildcard = (flags & (1u << 0)) != 0;
  arm.terminates = (flags & (1u << 1)) != 0;
  arm.positional = (flags & (1u << 2)) != 0;
  arm.is_struct_pattern = (flags & (1u << 3)) != 0;
  const size_t vn = r.Count(kAstCodecMaxVecItems, 4);
  if (r.failed_) {
    return;
  }
  arm.values.resize(vn);
  for (size_t i = 0; i < vn; ++i) {
    arm.values[i].low = ReadOptExpr();
    arm.values[i].high = ReadOptExpr();
    arm.values[i].span = r.ReadSpan();
    arm.values[i].exclusive = r.ReadBool();
  }
  if (r.ReadBool()) {
    arm.pattern = std::make_shared<MatchPattern>();
    ReadMatchPattern(*arm.pattern);
  }
  const size_t ppn = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  arm.payload_patterns.resize(ppn);
  for (size_t i = 0; i < ppn; ++i) {
    if (r.ReadBool()) {
      arm.payload_patterns[i] = std::make_shared<MatchPattern>();
      ReadMatchPattern(*arm.payload_patterns[i]);
    }
  }
  arm.or_group = static_cast<uint32_t>(r.ReadVarUint());
  const size_t altn = r.Count(kAstCodecMaxVecItems, 4);
  if (r.failed_) {
    return;
  }
  arm.alternatives.resize(altn);
  for (size_t i = 0; i < altn; ++i) {
    auto& alt = arm.alternatives[i];
    alt.span = r.ReadSpan();
    alt.variant = r.ReadString();
    const size_t afn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    alt.fields.resize(afn);
    for (size_t j = 0; j < afn; ++j) {
      alt.fields[j] = r.ReadString();
    }
    const size_t abn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    alt.bindings.resize(abn);
    for (size_t j = 0; j < abn; ++j) {
      alt.bindings[j] = r.ReadString();
    }
    const size_t apn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    alt.payload_patterns.resize(apn);
    for (size_t j = 0; j < apn; ++j) {
      if (r.ReadBool()) {
        alt.payload_patterns[j] = std::make_shared<MatchPattern>();
        ReadMatchPattern(*alt.payload_patterns[j]);
      }
    }
    alt.positional = r.ReadBool();
    if (r.failed_) {
      return;
    }
  }
  arm.guard = ReadOptExpr();
  arm.expr = ReadOptExpr();
  arm.body = ReadOptStmt();
  ReadTargetPreds(arm.target_conditions);
}

void AstDecoder::ReadExpr(Expr& e) {
  const CodecReader::DepthGuard dg(r);
  if (!dg.ok || !r.CountNode()) {
    return;
  }
  r.expr_by_id_.push_back(&e);
  const uint8_t kind_raw = r.ReadU8();
  const uint8_t lit_raw = r.ReadU8();
  if (r.failed_ || kind_raw > static_cast<uint8_t>(Expr::PointerMethod) ||
      lit_raw > static_cast<uint8_t>(Expr::Literal::DirEntries)) {
    r.Fail();
    return;
  }
  e.kind = static_cast<Expr::Kind>(kind_raw);
  e.literal = static_cast<Expr::Literal>(lit_raw);
  e.span = r.ReadSpan();
  e.text = r.ReadString();
  const uint32_t flags = r.ReadU32();
  auto get_bit = [&](unsigned bit) noexcept {
    return (flags & (uint32_t{1} << bit)) != 0;
  };
  e.parenthesized = get_bit(0);
  e.raw_value_read = get_bit(1);
  e.range_index = get_bit(2);
  e.rest_defaults = get_bit(3);
  e.type_args_on_type = get_bit(4);
  e.self_spelled = get_bit(5);
  e.params_pack = get_bit(6);
  e.borrow_carried = get_bit(7);
  e.is_place = get_bit(8);
  e.mutable_place = get_bit(9);
  e.redundant_cast = get_bit(11);
  e.union_member = get_bit(12);
  e.terminates = get_bit(13);
  e.statement_match = get_bit(14);
  e.operands_first = get_bit(15);
  e.fresh_loan = get_bit(16);
  e.carried_view = get_bit(17);
  e.store_result = get_bit(18);
  e.moves_opaque_inputs = get_bit(19);
  e.scoped_spawn = get_bit(20);
  e.interpolation = get_bit(21);
  e.prechecked = get_bit(22);
  e.result_constructor = get_bit(23);
  e.layout_query = get_bit(24);
  e.embed_pending = get_bit(25);
  e.autoref = get_bit(26);

  const uint16_t ext = r.ReadU16();
  ReadType(e.type);

  if (ext & (1u << 0)) {
    const size_t an = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.args.reserve(an);
    for (size_t i = 0; i < an; ++i) {
      e.args.push_back(ReadOptExpr());
      if (r.failed_) {
        return;
      }
    }
  }
  if (ext & (1u << 1)) {
    const size_t mn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.arms.reserve(mn);
    for (size_t i = 0; i < mn; ++i) {
      if (r.ReadBool()) {
        auto arm = make_match_arm<MatchArm>();
        ReadMatchArm(*arm);
        e.arms.push_back(std::move(arm));
      } else {
        e.arms.push_back(nullptr);
      }
      if (r.failed_) {
        return;
      }
    }
  }
  if (ext & (1u << 2)) {
    e.count = ReadSharedExpr();
  }
  if (ext & (1u << 3)) {
    Type ct;
    ReadType(ct);
    e.cast_type = std::move(ct);
  }
  if (ext & (1u << 4)) {
    e.constant = r.ReadWideConst();
  }
  if (ext & (1u << 5)) {
    e.floating_constant = r.ReadF64();
  }
  if (ext & (1u << 6)) {
    e.symbol = static_cast<int>(r.ReadVarInt());
    e.dyn_slot = static_cast<int>(r.ReadVarInt());
    e.wrap = static_cast<int>(r.ReadVarInt());
  }
  if (ext & (1u << 7)) {
    e.link_name = r.ReadString();
  }
  if (ext & (1u << 8)) {
    e.type_args = ReadTypeArgs();
  }
  if (ext & (1u << 9)) {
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
    e.bound_arguments = std::move(ba);
  }
  if (ext & (1u << 10)) {
    if (r.ReadBool()) {
      e.borrow_source = static_cast<size_t>(r.ReadVarUint());
    }
    const size_t bfn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.borrow_field.resize(bfn);
    for (size_t i = 0; i < bfn; ++i) {
      e.borrow_field[i] = static_cast<size_t>(r.ReadVarUint());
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
      e.borrow_sources_more = std::move(bsm);
    }
  }
  if (ext & (1u << 11)) {
    e.packed_align = r.ReadVarUint();
    e.bit_width = r.ReadVarUint();
    e.tree_depth = static_cast<size_t>(r.ReadVarUint());
    e.module_segments = static_cast<size_t>(r.ReadVarUint());
  }
  if (ext & (1u << 12)) {
    const size_t fnn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.field_names.resize(fnn);
    for (size_t i = 0; i < fnn; ++i) {
      e.field_names[i] = r.ReadString();
    }
    const size_t fin = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.field_indices.resize(fin);
    for (size_t i = 0; i < fin; ++i) {
      e.field_indices[i] = static_cast<size_t>(r.ReadVarUint());
    }
  }
}

void AstDecoder::ReadStmt(Stmt& s) {
  const CodecReader::DepthGuard dg(r);
  if (!dg.ok || !r.CountNode()) {
    return;
  }
  r.stmt_by_id_.push_back(&s);
  const uint8_t kind_raw = r.ReadU8();
  if (r.failed_ || kind_raw > static_cast<uint8_t>(Stmt::ConstFor)) {
    r.Fail();
    return;
  }
  s.kind = static_cast<Stmt::Kind>(kind_raw);
  const uint16_t flags = r.ReadU16();
  s.mutable_binding = (flags & (1u << 0)) != 0;
  s.value_first = (flags & (1u << 1)) != 0;
  s.unsafe_block = (flags & (1u << 2)) != 0;
  s.if_let_pattern = (flags & (1u << 3)) != 0;
  s.range_for = (flags & (1u << 4)) != 0;
  s.for_in = (flags & (1u << 5)) != 0;
  s.for_exclusive = (flags & (1u << 6)) != 0;
  s.for_enumerate = (flags & (1u << 7)) != 0;
  s.destructure_part = (flags & (1u << 8)) != 0;
  s.destructure_end = (flags & (1u << 9)) != 0;
  s.async_let = (flags & (1u << 14)) != 0;
  s.consume_self = (flags & (1u << 15)) != 0;
  s.span = r.ReadSpan();
  s.symbol = static_cast<int>(r.ReadVarInt());
  s.loop_depth = static_cast<int>(r.ReadVarInt());
  s.name = r.ReadString();
  if (flags & (1u << 13)) {
    s.op = r.ReadString();
    s.label = r.ReadString();
  }
  if (flags & (1u << 10)) {
    auto d = std::make_shared<Stmt::Destructure>();
    ReadType(d->type);
    const size_t fn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    d->fields.resize(fn);
    for (size_t i = 0; i < fn; ++i) {
      d->fields[i] = r.ReadString();
    }
    const size_t nn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    d->names.resize(nn);
    for (size_t i = 0; i < nn; ++i) {
      d->names[i] = r.ReadString();
    }
    const size_t sn = r.Count(kAstCodecMaxVecItems, 2);
    if (r.failed_) {
      return;
    }
    d->spans.resize(sn);
    for (size_t i = 0; i < sn; ++i) {
      d->spans[i] = r.ReadSpan();
    }
    const size_t in = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    d->indices.resize(in);
    for (size_t i = 0; i < in; ++i) {
      d->indices[i] = static_cast<size_t>(r.ReadVarUint());
    }
    d->arity = static_cast<size_t>(r.ReadVarUint());
    d->rest = r.ReadBool();
    d->tuple = r.ReadBool();
    d->allow_ref = r.ReadBool();
    s.destructure = std::move(d);
  }
  if (flags & (1u << 11)) {
    auto cf = std::make_shared<Stmt::ConstForInfo>();
    const uint8_t cf_kind = r.ReadU8();
    if (r.failed_ ||
        cf_kind > static_cast<uint8_t>(Stmt::ConstForInfo::Kind::MethodSig)) {
      r.Fail();
      return;
    }
    cf->kind = static_cast<Stmt::ConstForInfo::Kind>(cf_kind);
    cf->var_name = r.ReadString();
    cf->var_span = r.ReadSpan();
    cf->param_name = r.ReadString();
    ReadGenericParams(cf->bounds);
    const size_t ptn = r.Count(kAstCodecMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    cf->prefix_types.resize(ptn);
    for (size_t i = 0; i < ptn; ++i) {
      ReadType(cf->prefix_types[i]);
    }
    ReadType(cf->target_type);
    ReadType(cf->field_type);
    cf->parent_variant_symbol = static_cast<int>(r.ReadVarInt());
    s.const_for = std::move(cf);
  }
  if (flags & (1u << 12)) {
    Type ann;
    ReadType(ann);
    s.annotation = std::move(ann);
  }
  ReadType(s.type);
  s.expr = ReadOptExpr();
  s.condition = ReadOptExpr();
  s.place = ReadOptExpr();
  const size_t stn = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  s.statements.reserve(stn);
  for (size_t i = 0; i < stn; ++i) {
    s.statements.push_back(ReadOptStmt());
    if (r.failed_) {
      return;
    }
  }
  s.body = ReadOptStmt();
  s.otherwise = ReadOptStmt();
  s.init = ReadOptStmt();
  s.increment = ReadOptStmt();
}

}  // namespace Agni::syntax_codec_internal
