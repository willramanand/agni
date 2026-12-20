#include "cache/snapshot/model_reader.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cache/snapshot/binary.h"
#include "cache/snapshot/format.h"
#include "cache/snapshot/references.h"
#include "language/Capabilities.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "source/Span.hpp"

namespace Agni::snapshot_internal {

namespace {
bool NamedAs(const Type& type, std::string_view name) {
  return type.form == Type::Named && type.name == name;
}
}  // namespace

void AstReader::ReadField(Field& f) {
  f.name = r.ReadString();
  ReadType(f.type, false);
  f.span = r.ReadSpan();
  f.public_symbol = r.ReadBool();
  f.package_only = r.ReadBool();
  f.doc = r.ReadSpan();
  ReadBuiltinAnns(f.annotations);
  ReadUserAnns(f.user_annotations);
  f.has_default = r.ReadBool();
}

void AstReader::ReadStructure(Structure& s, bool is_program_owned,
                              size_t struct_idx, Unit* fallback_std_unit) {
  auto dtor = ReadFnRef();
  if (dtor.kind != 0) {
    if (fixups) {
      fixups->struct_destructors.push_back({struct_idx, std::move(dtor)});
    } else {
      s.destructor = ResolveFn(dtor);
      if (!s.destructor) {
        r.Fail();
        return;
      }
    }
  }
  auto gunit = ReadUnitRef();
  if (!gunit.module_name.empty()) {
    if (fixups) {
      fixups->struct_generic_units.push_back({struct_idx, std::move(gunit)});
    } else {
      s.generic_unit = ResolveUnit(gunit);
      if (!s.generic_unit && fallback_std_unit) {
        s.generic_unit = fallback_std_unit;
      }
      if (!s.generic_unit) {
        r.Fail();
        return;
      }
    }
  } else if (!fixups && fallback_std_unit) {
    s.generic_unit = fallback_std_unit;
  }
  if (is_program_owned) {
    auto inst_of = ReadStructRef();
    if (!inst_of.module_name.empty()) {
      s.instance_of = ResolveStruct(inst_of);
      if (!s.instance_of) {
        r.Fail();
        return;
      }
    }
  }
  s.instance_depth = static_cast<size_t>(r.ReadVarUint());
  auto cl = ReadFnRef();
  if (cl.kind != 0) {
    if (fixups) {
      fixups->struct_closures.push_back({struct_idx, std::move(cl)});
    } else {
      s.closure = ResolveFn(cl);
      if (!s.closure) {
        r.Fail();
        return;
      }
    }
  }
  // G5.0: an operation type's async fn + frame. Only program-table entries
  // (`closure_environments`, resolved live) are operation types; a unit
  // structure naming one is corrupt. The async fn is a module fn (kind 1) that
  // is async.
  auto afn = ReadFnRef();
  if (afn.kind != 0) {
    if (fixups || afn.kind != 1) {
      r.Fail();
      return;
    }
    s.async_fn = ResolveFn(afn);
    if (!s.async_fn || !s.async_fn->async_function) {
      r.Fail();
      return;
    }
  }
  {
    const uint64_t states = r.ReadVarUint();
    if (r.failed_ || states > kMaxVecItems) {
      r.Fail();  // a state per await: bounded like any count, before narrowing
      return;
    }
    s.async_states = static_cast<size_t>(states);
  }
  {
    // Each slot is >= 3 bytes (three varints).
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    if ((n != 0 || s.async_states != 0) && !s.async_fn) {
      r.Fail();
      return;
    }
    s.async_slots.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& slot = s.async_slots[i];
      // Range-check every wire integer before narrowing it (G5.0 review N5).
      const int64_t symbol = r.ReadVarInt();
      const uint64_t value = r.ReadVarUint();
      const uint64_t flag = r.ReadVarUint();
      if (r.failed_ || symbol < std::numeric_limits<int>::min() ||
          symbol > std::numeric_limits<int>::max() || value >= kMaxVecItems ||
          flag > kMaxVecItems) {
        r.Fail();
        return;
      }
      slot.symbol = static_cast<int>(symbol);
      slot.value = static_cast<size_t>(value);
      slot.flag = flag == 0 ? SIZE_MAX : static_cast<size_t>(flag - 1);
    }
  }
  s.span = r.ReadSpan();
  s.doc = r.ReadSpan();
  {
    const size_t n = r.Count(kMaxVecItems, 4);
    if (r.failed_) {
      return;
    }
    s.fields.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadField(s.fields[i]);
    }
  }
  // Lowering indexes the frame's fields by slot: every slot names a field, a
  // laid-out frame starts with its `$state` u32, and a drop flag is a bool
  // (G5.0). (A generic fn's template op is never laid out: no slots, fields =
  // its parameters.)
  if (!s.async_slots.empty() &&
      (s.fields.empty() || s.fields[0].name != "$state" ||
       !NamedAs(s.fields[0].type, "u32"))) {
    r.Fail();
    return;
  }
  for (const auto& slot : s.async_slots) {
    if (slot.value == 0 || slot.value >= s.fields.size() ||
        (slot.flag != SIZE_MAX &&
         (slot.flag == 0 || slot.flag >= s.fields.size() ||
          !NamedAs(s.fields[slot.flag].type, "bool")))) {
      r.Fail();
      return;
    }
  }
  ReadGenericParams(s.generics);
  {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    s.written_fields.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadType(s.written_fields[i], false);
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    s.instance_args.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadType(s.instance_args[i], false);
    }
  }
  ReadTargetPreds(s.target_conditions);
  ReadBuiltinAnns(s.annotations);
  ReadUserAnns(s.user_annotations);
  s.meta_annotation_targets = r.ReadU8();
  {
    const size_t n = r.Count(kMaxVecItems, 4);
    if (r.failed_) {
      return;
    }
    s.c_enum_members.resize(n);
    for (size_t i = 0; i < n; ++i) {
      s.c_enum_members[i].name = r.ReadString();
      s.c_enum_members[i].value = r.ReadString();
      s.c_enum_members[i].span = r.ReadSpan();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    s.linear_consumers.resize(n);
    for (size_t i = 0; i < n; ++i) {
      s.linear_consumers[i] = r.ReadString();
    }
  }
  s.name = r.ReadString();
  s.module_name = r.ReadString();
  ReadType(s.type, true);
  const uint32_t flags = static_cast<uint32_t>(r.ReadVarUint());
  s.public_symbol = (flags & (1u << 0)) != 0;
  s.poisoned = (flags & (1u << 1)) != 0;
  s.placeholder = (flags & (1u << 2)) != 0;
  s.c_layout = (flags & (1u << 3)) != 0;
  s.reflect = (flags & (1u << 4)) != 0;
  s.c_union = (flags & (1u << 5)) != 0;
  s.ref_struct = (flags & (1u << 6)) != 0;
  s.tuple = (flags & (1u << 7)) != 0;
  s.linear = (flags & (1u << 8)) != 0;
  s.closure_mutable = (flags & (1u << 9)) != 0;
  s.closure_once = (flags & (1u << 10)) != 0;
  s.distinct = (flags & (1u << 11)) != 0;
  s.c_enum = (flags & (1u << 12)) != 0;
  s.c_opaque = (flags & (1u << 13)) != 0;
  s.unsafe_share = (flags & (1u << 14)) != 0;
  s.unsafe_transfer = (flags & (1u << 15)) != 0;
  s.unsafe_reload_safe = (flags & (1u << 16)) != 0;
  s.not_share = (flags & (1u << 17)) != 0;
  s.not_transfer = (flags & (1u << 18)) != 0;
  s.not_reload_safe = (flags & (1u << 19)) != 0;
  s.not_copy = (flags & (1u << 20)) != 0;
  s.promised_copy = (flags & (1u << 21)) != 0;
  s.promised_plain = (flags & (1u << 22)) != 0;
  s.root_made = false;
  s.non_root_used = true;
  auto read_u8_vec = [&](std::vector<uint8_t>& v) {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    v.resize(n);
    for (size_t i = 0; i < n; ++i) {
      v[i] = r.ReadU8();
    }
  };
  read_u8_vec(s.share_needs);
  read_u8_vec(s.transfer_needs);
  read_u8_vec(s.reload_safe_needs);
  if (s.not_share) {
    s.not_share_span = r.ReadSpan();
  }
  if (s.not_transfer) {
    s.not_transfer_span = r.ReadSpan();
  }
  if (s.not_reload_safe) {
    s.not_reload_safe_span = r.ReadSpan();
  }
  if (s.not_copy) {
    s.not_copy_span = r.ReadSpan();
  }
  if (s.promised_copy) {
    s.promised_copy_span = r.ReadSpan();
    read_u8_vec(s.copy_needs);
    if (!s.copy_needs.empty() && s.copy_needs.size() > s.generics.size()) {
      r.Fail();
      return;
    }
  }
  if (s.promised_plain) {
    s.promised_plain_span = r.ReadSpan();
    read_u8_vec(s.plain_needs);
    if (!s.plain_needs.empty() && s.plain_needs.size() > s.generics.size()) {
      r.Fail();
      return;
    }
  }
  ReadCapFormulas(s.cap_formulas, s.generics.size());
  s.snapshot_hydrated = true;
}

void AstReader::ReadCapFormulas(CapFormulas& f, size_t param_count) {
  const bool valid = r.ReadBool();
  if (r.failed_ || !valid) {
    f = {};
    return;
  }
  const size_t node_count = r.Count(kMaxVecItems, 4);
  if (r.failed_ || node_count < 2) {
    r.Fail();
    return;
  }
  auto g = std::make_shared<CapFormulaGraph>();
  std::vector<uint32_t> local_to_id(node_count, 0);
  std::vector<uint32_t> depth(node_count, 0);
  local_to_id[0] = CapFormulaGraph::k_False;
  local_to_id[1] = CapFormulaGraph::k_True;
  for (size_t i = 2; i < node_count; ++i) {
    const uint8_t op = r.ReadU8();
    const uint8_t prop = r.ReadU8();
    const uint64_t param_idx = r.ReadVarUint();
    const uint64_t lhs = r.ReadVarUint();
    const uint64_t rhs = r.ReadVarUint();
    if (r.failed_ || op <= static_cast<uint8_t>(CapFormulaNode::Op::ConstTrue) ||
        op > static_cast<uint8_t>(CapFormulaNode::Op::Or)) {
      r.Fail();
      return;
    }
    const auto node_op = static_cast<CapFormulaNode::Op>(op);
    switch (node_op) {
      case CapFormulaNode::Op::Param:
        if (param_idx >= param_count ||
            param_idx > std::numeric_limits<uint16_t>::max() ||
            prop >= k_CapPropCount || lhs != 0 || rhs != 0) {
          r.Fail();
          return;
        }
        local_to_id[i] = g->MakeParam(static_cast<uint16_t>(param_idx),
                                       static_cast<CapProp>(prop));
        break;
      case CapFormulaNode::Op::ParamIsOptional:
      case CapFormulaNode::Op::ParamNotOptional:
        if (param_idx >= param_count ||
            param_idx > std::numeric_limits<uint16_t>::max() || prop != 0 ||
            lhs != 0 || rhs != 0) {
          r.Fail();
          return;
        }
        local_to_id[i] =
            g->MakeParamOpt(static_cast<uint16_t>(param_idx),
                              node_op == CapFormulaNode::Op::ParamIsOptional);
        break;
      case CapFormulaNode::Op::ParamNotLinear:
        if (param_idx >= param_count ||
            param_idx > std::numeric_limits<uint16_t>::max() || prop != 0 ||
            lhs != 0 || rhs != 0) {
          r.Fail();
          return;
        }
        local_to_id[i] =
            g->MakeParamNotLinear(static_cast<uint16_t>(param_idx));
        break;
      case CapFormulaNode::Op::And:
        if (param_idx != 0 || prop != 0 || lhs >= i || rhs >= i) {
          r.Fail();
          return;
        }
        depth[i] = 1 + std::max(depth[lhs], depth[rhs]);
        if (depth[i] > kStdSnapshotMaxDepth) {
          r.Fail();
          return;
        }
        local_to_id[i] = g->MakeAnd(local_to_id[lhs], local_to_id[rhs]);
        break;
      case CapFormulaNode::Op::Or:
        if (param_idx != 0 || prop != 0 || lhs >= i || rhs >= i) {
          r.Fail();
          return;
        }
        depth[i] = 1 + std::max(depth[lhs], depth[rhs]);
        if (depth[i] > kStdSnapshotMaxDepth) {
          r.Fail();
          return;
        }
        local_to_id[i] = g->MakeOr(local_to_id[lhs], local_to_id[rhs]);
        break;
      default:
        r.Fail();
        return;
    }
  }
  f.m_Graph = g;
  for (size_t p = 0; p < k_CapPropCount; ++p) {
    const uint64_t root = r.ReadVarUint();
    if (r.failed_ || root >= node_count) {
      r.Fail();
      f = {};
      return;
    }
    f.m_Props[p] = local_to_id[root];
  }
  f.m_Valid = true;
}

void AstReader::ReadEnumeration(Enumeration& e, bool is_program_owned,
                                size_t enum_idx) {
  e.name = r.ReadString();
  e.module_name = r.ReadString();
  ReadType(e.type, true);
  e.span = r.ReadSpan();
  e.public_symbol = r.ReadBool();
  ReadOptType(e.repr_type);
  e.repr_span = r.ReadSpan();
  {
    const size_t n = r.Count(kMaxVecItems, 4);
    if (r.failed_) {
      return;
    }
    e.variants.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& v = e.variants[i];
      v.name = r.ReadString();
      v.span = r.ReadSpan();
      const size_t fn = r.Count(kMaxVecItems, 4);
      if (r.failed_) {
        return;
      }
      v.fields.resize(fn);
      for (size_t j = 0; j < fn; ++j) {
        ReadField(v.fields[j]);
      }
      v.doc = r.ReadSpan();
      v.wraps = r.ReadBool();
      ReadTargetPreds(v.target_conditions);
      v.inactive = r.ReadBool();
      ReadUserAnns(v.user_annotations);
      if (auto ex = [&] {
            AstArenaPauseGuard pause;
            return ReadOptExpr();
          }()) {
        v.discriminant = to_shared_expr(std::move(ex));
      }
      v.has_discriminant = r.ReadBool();
      v.discriminant_value = r.ReadWide();
    }
  }
  ReadBuiltinAnns(e.annotations);
  ReadUserAnns(e.user_annotations);
  ReadGenericParams(e.generics);
  auto gunit = ReadUnitRef();
  if (!gunit.module_name.empty()) {
    if (fixups) {
      fixups->enum_generic_units.push_back({enum_idx, std::move(gunit)});
    } else {
      e.generic_unit = ResolveUnit(gunit);
      if (!e.generic_unit) {
        r.Fail();
        return;
      }
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    e.written_fields.resize(n);
    for (size_t i = 0; i < n; ++i) {
      const size_t fn = r.Count(kMaxVecItems, 3);
      if (r.failed_) {
        return;
      }
      e.written_fields[i].resize(fn);
      for (size_t j = 0; j < fn; ++j) {
        ReadType(e.written_fields[i][j], false);
      }
    }
  }
  if (is_program_owned) {
    auto inst_of = ReadEnumRef();
    if (!inst_of.module_name.empty()) {
      e.instance_of = ResolveEnum(inst_of);
      if (!e.instance_of) {
        r.Fail();
        return;
      }
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    e.instance_args.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadType(e.instance_args[i], false);
    }
  }
  e.instance_depth = static_cast<size_t>(r.ReadVarUint());
  auto dtor = ReadFnRef();
  if (dtor.kind != 0) {
    if (fixups) {
      fixups->enum_destructors.push_back({enum_idx, std::move(dtor)});
    } else {
      e.destructor = ResolveFn(dtor);
      if (!e.destructor) {
        r.Fail();
        return;
      }
    }
  }
  ReadTargetPreds(e.target_conditions);
  const uint16_t flags = r.ReadU16();
  e.ref_enum = (flags & (1u << 0)) != 0;
  e.linear = (flags & (1u << 1)) != 0;
  e.poisoned = (flags & (1u << 2)) != 0;
  e.placeholder = (flags & (1u << 3)) != 0;
  e.unsafe_share = (flags & (1u << 4)) != 0;
  e.unsafe_transfer = (flags & (1u << 5)) != 0;
  e.unsafe_reload_safe = (flags & (1u << 6)) != 0;
  e.not_share = (flags & (1u << 7)) != 0;
  e.not_transfer = (flags & (1u << 8)) != 0;
  e.not_reload_safe = (flags & (1u << 9)) != 0;
  e.not_copy = (flags & (1u << 10)) != 0;
  e.promised_copy = (flags & (1u << 11)) != 0;
  e.promised_plain = (flags & (1u << 12)) != 0;
  e.root_made = false;
  e.non_root_used = true;
  e.import_phase = static_cast<int>(r.ReadVarInt());
  e.reclaim = false;
  e.root_seen = false;
  e.post_check_only = false;
  e.doc = r.ReadSpan();
  auto read_u8_vec = [&](std::vector<uint8_t>& v) {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    v.resize(n);
    for (size_t i = 0; i < n; ++i) {
      v[i] = r.ReadU8();
    }
  };
  read_u8_vec(e.share_needs);
  read_u8_vec(e.transfer_needs);
  read_u8_vec(e.reload_safe_needs);
  if (e.not_share) {
    e.not_share_span = r.ReadSpan();
  }
  if (e.not_transfer) {
    e.not_transfer_span = r.ReadSpan();
  }
  if (e.not_reload_safe) {
    e.not_reload_safe_span = r.ReadSpan();
  }
  if (e.not_copy) {
    e.not_copy_span = r.ReadSpan();
  }
  if (e.promised_copy) {
    e.promised_copy_span = r.ReadSpan();
    read_u8_vec(e.copy_needs);
    if (!e.copy_needs.empty() && e.copy_needs.size() > e.generics.size()) {
      r.Fail();
      return;
    }
  }
  if (e.promised_plain) {
    e.promised_plain_span = r.ReadSpan();
    read_u8_vec(e.plain_needs);
    if (!e.plain_needs.empty() && e.plain_needs.size() > e.generics.size()) {
      r.Fail();
      return;
    }
  }
  ReadCapFormulas(e.cap_formulas, e.generics.size());
  e.snapshot_hydrated = true;
}

void AstReader::ReadAssocType(AssociatedType& a) {
  a.name = r.ReadString();
  ReadOptType(a.type);
  a.span = r.ReadSpan();
  ReadOptType(a.resolved);
  a.ref = r.ReadBool();
  a.doc = r.ReadSpan();
  a.head = static_cast<size_t>(r.ReadVarUint());
  ReadGenericParams(a.bound);
  a.bound_resolved = r.ReadBool();
}

void AstReader::ReadAssocConst(AssociatedConst& c) {
  c.name = r.ReadString();
  ReadType(c.type, false);
  c.span = r.ReadSpan();
  c.doc = r.ReadSpan();
  c.head = static_cast<size_t>(r.ReadVarUint());
  ReadOptType(c.resolved);
}

}  // namespace Agni::snapshot_internal
