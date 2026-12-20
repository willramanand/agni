#include "cache/snapshot/model_reader.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "cache/snapshot/ModelReaderInternal.hpp"
#include "cache/snapshot/binary.h"
#include "cache/snapshot/format.h"
#include "cache/snapshot/references.h"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/GenericParam.hpp"
#include "model/StorePlan.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"

namespace Agni::snapshot_internal {

E AstReader::ReadOptExpr() {
  if (!r.ReadBool()) {
    return nullptr;
  }
  auto e = make_expr();
  ReadExpr(*e);
  if (r.failed_) {
    return nullptr;
  }
  return e;
}

void AstReader::ReadMatchValuePattern(MatchValuePattern& vp) {
  vp.low = ReadOptExpr();
  vp.high = ReadOptExpr();
  vp.span = r.ReadSpan();
  vp.exclusive = r.ReadBool();
}

std::shared_ptr<MatchPattern> AstReader::ReadMatchPattern() {
  const DepthGuard dg(r);
  if (!dg.ok) {
    return nullptr;
  }
  AstArenaPauseGuard pause;
  auto mp = std::make_shared<MatchPattern>();
  const uint8_t k = r.ReadU8();
  if (k > static_cast<uint8_t>(MatchPattern::Kind::Variant)) {
    r.Fail();
    return nullptr;
  }
  mp->kind = static_cast<MatchPattern::Kind>(k);
  mp->span = r.ReadSpan();
  mp->name = r.ReadString();
  ReadOptType(mp->struct_type);
  const size_t en = r.Count(kMaxVecItems, 3);
  if (r.failed_) {
    return nullptr;
  }
  mp->entries.resize(en);
  for (size_t i = 0; i < en; ++i) {
    mp->entries[i].key = r.ReadString();
    mp->entries[i].span = r.ReadSpan();
    if (r.ReadBool()) {
      mp->entries[i].sub = ReadMatchPattern();
      if (r.failed_) {
        return nullptr;
      }
    }
  }
  const size_t vn = r.Count(kMaxVecItems, 3);
  if (r.failed_) {
    return nullptr;
  }
  mp->values.resize(vn);
  for (size_t i = 0; i < vn; ++i) {
    ReadMatchValuePattern(mp->values[i]);
    if (r.failed_) {
      return nullptr;
    }
  }
  mp->bool_val = r.ReadBool();
  mp->arity = static_cast<size_t>(r.ReadVarUint());
  mp->rest = r.ReadBool();
  return mp;
}

void AstReader::ReadMatchArm(MatchArm& arm) {
  const DepthGuard dg(r);
  if (!dg.ok) {
    return;
  }
  arm.span = r.ReadSpan();
  arm.variant = r.ReadString();
  auto read_strs = [&](std::vector<std::string>& v) {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    v.resize(n);
    for (size_t i = 0; i < n; ++i) {
      v[i] = r.ReadString();
    }
  };
  read_strs(arm.fields);
  read_strs(arm.bindings);
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    arm.field_indices.resize(n);
    for (size_t i = 0; i < n; ++i) {
      arm.field_indices[i] = static_cast<size_t>(r.ReadVarUint());
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    arm.symbols.resize(n);
    for (size_t i = 0; i < n; ++i) {
      arm.symbols[i] = static_cast<int>(r.ReadVarInt());
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    arm.types.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadType(arm.types[i], false);
    }
  }
  arm.variant_index = static_cast<size_t>(r.ReadVarUint());
  const uint8_t flags = r.ReadU8();
  arm.wildcard = (flags & (1u << 0)) != 0;
  arm.terminates = (flags & (1u << 1)) != 0;
  arm.positional = (flags & (1u << 2)) != 0;
  arm.is_struct_pattern = (flags & (1u << 3)) != 0;
  {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    arm.values.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadMatchValuePattern(arm.values[i]);
    }
  }
  if (r.ReadBool()) {
    arm.pattern = ReadMatchPattern();
    if (r.failed_) {
      return;
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    arm.payload_patterns.resize(n);
    for (size_t i = 0; i < n; ++i) {
      if (r.ReadBool()) {
        arm.payload_patterns[i] = ReadMatchPattern();
        if (r.failed_) {
          return;
        }
      }
    }
  }
  arm.or_group = static_cast<uint32_t>(r.ReadVarUint());
  {
    const size_t altn = r.Count(kMaxVecItems, 4);
    if (r.failed_) {
      return;
    }
    arm.alternatives.resize(altn);
    for (size_t i = 0; i < altn; ++i) {
      auto& alt = arm.alternatives[i];
      alt.span = r.ReadSpan();
      alt.variant = r.ReadString();
      read_strs(alt.fields);
      read_strs(alt.bindings);
      const size_t apn = r.Count(kMaxVecItems, 1);
      if (r.failed_) {
        return;
      }
      alt.payload_patterns.resize(apn);
      for (size_t j = 0; j < apn; ++j) {
        if (r.ReadBool()) {
          alt.payload_patterns[j] = ReadMatchPattern();
          if (r.failed_) {
            return;
          }
        }
      }
      alt.positional = r.ReadBool();
      if (r.failed_) {
        return;
      }
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    arm.field_paths.resize(n);
    for (size_t i = 0; i < n; ++i) {
      const size_t pn = r.Count(kMaxVecItems, 1);
      if (r.failed_) {
        return;
      }
      arm.field_paths[i].resize(pn);
      for (size_t j = 0; j < pn; ++j) {
        arm.field_paths[i][j] = static_cast<size_t>(r.ReadVarUint());
      }
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 4);
    if (r.failed_) {
      return;
    }
    arm.field_tests.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& ft = arm.field_tests[i];
      const size_t pn = r.Count(kMaxVecItems, 1);
      if (r.failed_) {
        return;
      }
      ft.path.resize(pn);
      for (size_t j = 0; j < pn; ++j) {
        ft.path[j] = static_cast<size_t>(r.ReadVarUint());
      }
      const size_t rn = r.Count(kMaxVecItems, 2);
      if (r.failed_) {
        return;
      }
      ft.ranges.resize(rn);
      for (size_t j = 0; j < rn; ++j) {
        ft.ranges[j].low = r.ReadWide();
        ft.ranges[j].high = r.ReadWide();
      }
      ReadType(ft.type, false);
      ft.is_bool = r.ReadBool();
      ft.bool_val = r.ReadBool();
      ft.span = r.ReadSpan();
      ft.is_tag = r.ReadBool();
      ft.tag = static_cast<size_t>(r.ReadVarUint());
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    arm.drop_paths.resize(n);
    for (size_t i = 0; i < n; ++i) {
      const size_t pn = r.Count(kMaxVecItems, 1);
      if (r.failed_) {
        return;
      }
      arm.drop_paths[i].first.resize(pn);
      for (size_t j = 0; j < pn; ++j) {
        arm.drop_paths[i].first[j] = static_cast<size_t>(r.ReadVarUint());
      }
      ReadType(arm.drop_paths[i].second, false);
    }
  }
  arm.guard = ReadOptExpr();
  arm.expr = ReadOptExpr();
  arm.body = ReadOptStmt();
  ReadTargetPreds(arm.target_conditions);
}

void AstReader::ReadExpr(Expr& e) {
  const DepthGuard dg(r);
  if (!dg.ok) {
    return;
  }
  const uint8_t k = r.ReadU8();
  const uint8_t lit = r.ReadU8();
  if (r.failed_ || k > static_cast<uint8_t>(Expr::PointerMethod) ||
      lit > static_cast<uint8_t>(Expr::Literal::DirEntries)) {
    r.Fail();
    return;
  }
  e.kind = static_cast<Expr::Kind>(k);
  e.literal = static_cast<Expr::Literal>(lit);
  e.span = r.ReadSpan();
  e.text = r.ReadString();
  const uint32_t flags = static_cast<uint32_t>(r.ReadVarUint());
  const uint16_t ext = r.ReadU16();
  if (r.failed_) {
    return;
  }
  e.parenthesized = (flags & (1u << 0)) != 0;
  e.raw_value_read = (flags & (1u << 1)) != 0;
  e.range_index = (flags & (1u << 2)) != 0;
  e.rest_defaults = (flags & (1u << 3)) != 0;
  e.type_args_on_type = (flags & (1u << 4)) != 0;
  e.self_spelled = (flags & (1u << 5)) != 0;
  e.params_pack = (flags & (1u << 6)) != 0;
  e.borrow_carried = (flags & (1u << 7)) != 0;
  e.is_place = (flags & (1u << 8)) != 0;
  e.mutable_place = (flags & (1u << 9)) != 0;
  e.redundant_cast = (flags & (1u << 11)) != 0;
  e.union_member = (flags & (1u << 12)) != 0;
  e.terminates = (flags & (1u << 13)) != 0;
  e.statement_match = (flags & (1u << 14)) != 0;
  e.operands_first = (flags & (1u << 15)) != 0;
  e.fresh_loan = (flags & (1u << 16)) != 0;
  e.carried_view = (flags & (1u << 17)) != 0;
  e.store_result = (flags & (1u << 18)) != 0;
  e.scoped_spawn = (flags & (1u << 19)) != 0;
  e.interpolation = (flags & (1u << 20)) != 0;
  e.prechecked = (flags & (1u << 21)) != 0;
  e.result_constructor = (flags & (1u << 22)) != 0;
  e.layout_query = (flags & (1u << 23)) != 0;
  e.embed_pending = (flags & (1u << 24)) != 0;
  e.moves_opaque_inputs = (flags & (1u << 25)) != 0;
  e.autoref = (flags & (1u << 26)) != 0;

  ReadType(e.type, false);
  if (ext & (1u << 0)) {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.args.resize(n);
    for (size_t i = 0; i < n; ++i) {
      e.args[i] = ReadOptExpr();
      if (r.failed_) {
        return;
      }
    }
  }
  if (ext & (1u << 1)) {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.arms.resize(n);
    for (size_t i = 0; i < n; ++i) {
      if (r.ReadBool()) {
        e.arms[i] = make_match_arm();
        ReadMatchArm(*e.arms[i]);
        if (r.failed_) {
          return;
        }
      }
    }
  }
  if (ext & (1u << 2)) {
    AstArenaPauseGuard pause;
    auto c = std::make_shared<Expr>();
    ReadExpr(*c);
    e.count = std::move(c);
  }
  if (ext & (1u << 3)) {
    Type ct;
    ReadType(ct, false);
    e.cast_type = std::move(ct);
  }
  if (ext & (1u << 4)) {
    e.constant = r.ReadWide();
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

  StdSnapshotUnitFixups::ExprPtrFixup efix;
  efix.expr = &e;
  bool need_efix = false;
  if (ext & (1u << 9)) {
    auto ic = ReadInstanceCallRaw();
    if (fixups) {
      efix.instance_call = std::move(ic);
      need_efix = true;
    } else if (live_by_mod && live_program) {
      auto made = std::make_shared<InstanceCall>();
      made->generic = ResolveFn(ic.first);
      if (!made->generic) {
        r.Fail();
        return;
      }
      made->args = std::move(ic.second);
      e.instance_call = std::move(made);
    }
  }
  if (ext & (1u << 10)) {
    auto bi = ReadIfaceRef();
    auto di = ReadIfaceRef();
    if (!bi.module_name.empty()) {
      if (fixups) {
        efix.bound_iface = std::move(bi);
        need_efix = true;
      } else {
        e.bound_interface = ResolveIface(bi).second;
        if (!e.bound_interface) {
          r.Fail();
          return;
        }
      }
    }
    if (!di.module_name.empty()) {
      if (fixups) {
        efix.dyn_iface = std::move(di);
        need_efix = true;
      } else {
        e.dyn_interface = ResolveIface(di).second;
        if (!e.dyn_interface) {
          r.Fail();
          return;
        }
      }
    }
    if (r.ReadBool()) {
      const size_t n = r.Count(kMaxVecItems, 1);
      if (r.failed_) {
        return;
      }
      if (fixups) {
        efix.has_dyn_slot_calls = true;
        efix.dyn_slot_calls.resize(n);
        for (size_t i = 0; i < n; ++i) {
          if (r.ReadBool()) {
            efix.dyn_slot_calls[i] = ReadInstanceCallRaw();
          }
        }
        need_efix = true;
      } else {
        auto vec = std::make_shared<
            std::vector<std::shared_ptr<const InstanceCall>>>();
        vec->resize(n);
        for (size_t i = 0; i < n; ++i) {
          if (r.ReadBool()) {
            auto ic = ReadInstanceCallRaw();
            auto made = std::make_shared<InstanceCall>();
            made->generic = ResolveFn(ic.first);
            if (!made->generic) {
              r.Fail();
              return;
            }
            made->args = std::move(ic.second);
            (*vec)[i] = std::move(made);
          }
        }
        e.dyn_slot_calls = std::move(vec);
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
      e.bound_arguments = std::move(ba);
    }
  }
  if (need_efix && fixups) {
    fixups->expr_ptrs.push_back(std::move(efix));
  }
  if (ext & (1u << 11)) {
    if (r.ReadBool()) {
      e.borrow_source = static_cast<size_t>(r.ReadVarUint());
    }
    const size_t bfn = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.borrow_field.resize(bfn);
    for (size_t i = 0; i < bfn; ++i) {
      e.borrow_field[i] = static_cast<size_t>(r.ReadVarUint());
    }
    if (r.ReadBool()) {
      const size_t bmn = r.Count(kMaxVecItems, 1);
      if (r.failed_) {
        return;
      }
      auto bm = std::make_shared<std::vector<size_t>>();
      bm->resize(bmn);
      for (size_t i = 0; i < bmn; ++i) {
        (*bm)[i] = static_cast<size_t>(r.ReadVarUint());
      }
      e.borrow_sources_more = std::move(bm);
    }
    e.store_into = ReadStorePlan();
  }
  if (ext & (1u << 12)) {
    e.packed_align = r.ReadVarUint();
    e.bit_width = r.ReadVarUint();
    e.tree_depth = static_cast<size_t>(r.ReadVarUint());
    e.module_segments = static_cast<size_t>(r.ReadVarUint());
  }
  if (ext & (1u << 13)) {
    const size_t fnn = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.field_names.resize(fnn);
    for (size_t i = 0; i < fnn; ++i) {
      e.field_names[i] = r.ReadString();
    }
    const size_t fin = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.field_indices.resize(fin);
    for (size_t i = 0; i < fin; ++i) {
      e.field_indices[i] = static_cast<size_t>(r.ReadVarUint());
    }
  }
}

S AstReader::ReadOptStmt() {
  if (!r.ReadBool()) {
    return nullptr;
  }
  auto s = make_stmt();
  ReadStmt(*s);
  if (r.failed_) {
    return nullptr;
  }
  return s;
}

void AstReader::ReadStmt(Stmt& s) {
  const DepthGuard dg(r);
  if (!dg.ok) {
    return;
  }
  const uint8_t k = r.ReadU8();
  if (r.failed_ || k > static_cast<uint8_t>(Stmt::ConstFor)) {
    r.Fail();
    return;
  }
  s.kind = static_cast<Stmt::Kind>(k);
  const uint16_t flags = r.ReadU16();
  if (r.failed_) {
    return;
  }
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
    ReadType(d->type, false);
    const size_t fn = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    d->fields.resize(fn);
    for (size_t i = 0; i < fn; ++i) {
      d->fields[i] = r.ReadString();
    }
    const size_t nn = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    d->names.resize(nn);
    for (size_t i = 0; i < nn; ++i) {
      d->names[i] = r.ReadString();
    }
    const size_t sn = r.Count(kMaxVecItems, 2);
    if (r.failed_) {
      return;
    }
    d->spans.resize(sn);
    for (size_t i = 0; i < sn; ++i) {
      d->spans[i] = r.ReadSpan();
    }
    const size_t in = r.Count(kMaxVecItems, 1);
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
    const uint8_t ck = r.ReadU8();
    if (ck > static_cast<uint8_t>(Stmt::ConstForInfo::Kind::MethodSig)) {
      r.Fail();
      return;
    }
    cf->kind = static_cast<Stmt::ConstForInfo::Kind>(ck);
    cf->var_name = r.ReadString();
    cf->var_span = r.ReadSpan();
    cf->param_name = r.ReadString();
    ReadGenericParams(cf->bounds);
    const size_t pn = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    cf->prefix_types.resize(pn);
    for (size_t i = 0; i < pn; ++i) {
      ReadType(cf->prefix_types[i], false);
    }
    ReadType(cf->target_type, false);
    ReadType(cf->field_type, false);
    cf->parent_variant_symbol = static_cast<int>(r.ReadVarInt());
    s.const_for = std::move(cf);
  }
  if (flags & (1u << 12)) {
    Type at;
    ReadType(at, false);
    s.annotation = std::move(at);
  }
  ReadType(s.type, false);
  s.expr = ReadOptExpr();
  s.condition = ReadOptExpr();
  s.place = ReadOptExpr();
  const size_t stn = r.Count(kMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  s.statements.resize(stn);
  for (size_t i = 0; i < stn; ++i) {
    s.statements[i] = ReadOptStmt();
    if (r.failed_) {
      return;
    }
  }
  s.body = ReadOptStmt();
  s.otherwise = ReadOptStmt();
  s.init = ReadOptStmt();
  s.increment = ReadOptStmt();
}

}  // namespace Agni::snapshot_internal
