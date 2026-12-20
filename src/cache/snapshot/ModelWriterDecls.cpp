#include "cache/snapshot/model_writer.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "cache/snapshot/binary.h"
#include "cache/snapshot/pointer_lookup.h"
#include "language/Capabilities.hpp"
#include "model/Declarations.hpp"

namespace Agni::snapshot_internal {

void AstWriter::WriteField(const Field& f) {
  w.WriteString(f.name);
  WriteType(f.type);
  w.WriteSpan(f.span);
  w.WriteBool(f.public_symbol);
  w.WriteBool(f.package_only);
  w.WriteSpan(f.doc);
  WriteBuiltinAnns(f.annotations);
  WriteUserAnns(f.user_annotations);
  w.WriteBool(f.has_default);
}

void AstWriter::WriteStructure(const Structure& s, bool is_program_owned) {
  if (!s.async_fn && (!s.async_slots.empty() || s.async_states != 0)) {
    ok = false;  // a frame layout without its async fn: not an operation type
    return;
  }
  WriteFnRef(s.destructor);
  // `Structure::interface_methods` is persisted in
  // `ProgramTablesBlob::struct_interface_methods` so cross-module stdlib impls
  // (`std.path` -> `StringView impl PathLike`, etc.) survive subset-filtered
  // union-merges.
  if (s.tuple) {
    auto* saved_touched = touched_modules;
    touched_modules =
        nullptr;  // tuple's `generic_unit` is an arbitrary first-creator unit
    if (s.generic_unit && ptrs.unit_to_mod.contains(s.generic_unit)) {
      WriteUnitRef(s.generic_unit);
    } else {
      // Pure-stdlib tuple first created by `units[0]`: serialize empty and let
      // `read_structure` assign `fallback_std_unit`.
      w.WriteString("");
    }
    touched_modules = saved_touched;
  } else {
    WriteUnitRef(s.generic_unit);
  }
  if (is_program_owned) {
    WriteStructRef(s.instance_of);
  }
  w.WriteVarUint(s.instance_depth);
  WriteFnRef(s.closure);
  // G5.0: an async fn's operation type: its fn and the frame the async
  // transform laid out (slot value / flag = field indices; flag 0 = none, else
  // index + 1).
  WriteFnRef(s.async_fn);
  w.WriteVarUint(s.async_states);
  w.WriteVarUint(s.async_slots.size());
  for (const auto& slot : s.async_slots) {
    w.LocalSym(slot.symbol);
    w.WriteVarUint(slot.value);
    w.WriteVarUint(slot.flag == SIZE_MAX ? 0 : uint64_t{slot.flag} + 1);
  }
  w.WriteSpan(s.span);
  w.WriteSpan(s.doc);
  w.WriteVarUint(s.fields.size());
  for (const auto& fld : s.fields) {
    WriteField(fld);
  }
  WriteGenericParams(s.generics);
  w.WriteVarUint(s.written_fields.size());
  for (const auto& wf : s.written_fields) {
    WriteType(wf);
  }
  w.WriteVarUint(s.instance_args.size());
  for (const auto& ia : s.instance_args) {
    WriteType(ia);
  }
  WriteTargetPreds(s.target_conditions);
  WriteBuiltinAnns(s.annotations);
  WriteUserAnns(s.user_annotations);
  w.WriteU8(s.meta_annotation_targets);
  w.WriteVarUint(s.c_enum_members.size());
  for (const auto& m : s.c_enum_members) {
    w.WriteString(m.name);
    w.WriteString(m.value);
    w.WriteSpan(m.span);
  }
  w.WriteVarUint(s.linear_consumers.size());
  for (const auto& lc : s.linear_consumers) {
    w.WriteString(lc);
  }
  w.WriteString(s.name);
  w.WriteString(s.module_name);
  WriteType(s.type);
  uint32_t flags = 0;
  auto set_bit = [&](unsigned bit, bool v) {
    if (v) {
      flags |= (uint32_t{1} << bit);
    }
  };
  set_bit(0, s.public_symbol);
  set_bit(1, s.poisoned);
  set_bit(2, s.placeholder);
  set_bit(3, s.c_layout);
  set_bit(4, s.reflect);
  set_bit(5, s.c_union);
  set_bit(6, s.ref_struct);
  set_bit(7, s.tuple);
  set_bit(8, s.linear);
  set_bit(9, s.closure_mutable);
  set_bit(10, s.closure_once);
  set_bit(11, s.distinct);
  set_bit(12, s.c_enum);
  set_bit(13, s.c_opaque);
  set_bit(14, s.unsafe_share);
  set_bit(15, s.unsafe_transfer);
  set_bit(16, s.unsafe_reload_safe);
  set_bit(17, s.not_share);
  set_bit(18, s.not_transfer);
  set_bit(19, s.not_reload_safe);
  set_bit(20, s.not_copy);
  set_bit(21, s.promised_copy);
  set_bit(22, s.promised_plain);
  w.WriteVarUint(flags);
  w.WriteVarUint(s.share_needs.size());
  for (const uint8_t x : s.share_needs) {
    w.WriteU8(x);
  }
  w.WriteVarUint(s.transfer_needs.size());
  for (const uint8_t x : s.transfer_needs) {
    w.WriteU8(x);
  }
  w.WriteVarUint(s.reload_safe_needs.size());
  for (const uint8_t x : s.reload_safe_needs) {
    w.WriteU8(x);
  }
  if (s.not_share) {
    w.WriteSpan(s.not_share_span);
  }
  if (s.not_transfer) {
    w.WriteSpan(s.not_transfer_span);
  }
  if (s.not_reload_safe) {
    w.WriteSpan(s.not_reload_safe_span);
  }
  if (s.not_copy) {
    w.WriteSpan(s.not_copy_span);
  }
  if (s.promised_copy) {
    w.WriteSpan(s.promised_copy_span);
    w.WriteVarUint(s.copy_needs.size());
    for (const uint8_t x : s.copy_needs) {
      w.WriteU8(x);
    }
  }
  if (s.promised_plain) {
    w.WriteSpan(s.promised_plain_span);
    w.WriteVarUint(s.plain_needs.size());
    for (const uint8_t x : s.plain_needs) {
      w.WriteU8(x);
    }
  }
  WriteCapFormulas(s.cap_formulas);
}

void AstWriter::WriteCapFormulas(const CapFormulas& f) {
  const bool valid = f.m_Valid && f.m_Graph != nullptr;
  w.WriteBool(valid);
  if (!valid) {
    return;
  }
  const auto& src = f.m_Graph->m_Nodes;
  std::unordered_map<uint32_t, uint32_t> remap;
  std::vector<CapFormulaNode> local;
  local.push_back({CapFormulaNode::Op::ConstFalse, 0, 0, 0, 0});
  local.push_back({CapFormulaNode::Op::ConstTrue, 0, 0, 0, 0});
  remap.emplace(CapFormulaGraph::k_False, 0);
  remap.emplace(CapFormulaGraph::k_True, 1);
  struct Frame {
    uint32_t id;
    bool post;
  };
  std::vector<Frame> stack;
  for (const uint32_t root : f.m_Props) {
    if (root < 2 || root >= src.size() || remap.contains(root)) {
      continue;
    }
    stack.push_back({root, false});
    while (!stack.empty()) {
      const auto [id, post] = stack.back();
      stack.pop_back();
      if (id < 2 || id >= src.size() || remap.contains(id)) {
        continue;
      }
      CapFormulaNode node = src[id];
      if (!post &&
          (node.m_Op == CapFormulaNode::Op::And || node.m_Op == CapFormulaNode::Op::Or)) {
        stack.push_back({id, true});
        if (node.m_Rhs >= 2 && !remap.contains(node.m_Rhs)) {
          stack.push_back({node.m_Rhs, false});
        }
        if (node.m_Lhs >= 2 && !remap.contains(node.m_Lhs)) {
          stack.push_back({node.m_Lhs, false});
        }
        continue;
      }
      if (node.m_Op == CapFormulaNode::Op::And || node.m_Op == CapFormulaNode::Op::Or) {
        node.m_Lhs = remap[node.m_Lhs];
        node.m_Rhs = remap[node.m_Rhs];
      }
      const uint32_t local_id = static_cast<uint32_t>(local.size());
      remap.emplace(id, local_id);
      local.push_back(node);
    }
  }
  w.WriteVarUint(local.size());
  for (size_t i = 2; i < local.size(); ++i) {
    const auto& n = local[i];
    w.WriteU8(static_cast<uint8_t>(n.m_Op));
    w.WriteU8(n.m_Prop);
    w.WriteVarUint(n.m_ParamIndex);
    w.WriteVarUint(n.m_Lhs);
    w.WriteVarUint(n.m_Rhs);
  }
  for (const uint32_t root : f.m_Props) {
    const auto it = remap.find(root);
    w.WriteVarUint(it != remap.end() ? it->second : 0);
  }
}

void AstWriter::WriteEnumeration(const Enumeration& e, bool is_program_owned,
                                 const std::string* override_module_name) {
  w.WriteString(e.name);
  w.WriteString(override_module_name ? *override_module_name : e.module_name);
  WriteType(e.type);
  w.WriteSpan(e.span);
  w.WriteBool(e.public_symbol);
  WriteOptType(e.repr_type);
  w.WriteSpan(e.repr_span);
  w.WriteVarUint(e.variants.size());
  for (const auto& v : e.variants) {
    w.WriteString(v.name);
    w.WriteSpan(v.span);
    w.WriteVarUint(v.fields.size());
    for (const auto& f : v.fields) {
      WriteField(f);
    }
    w.WriteSpan(v.doc);
    w.WriteBool(v.wraps);
    WriteTargetPreds(v.target_conditions);
    w.WriteBool(v.inactive);
    WriteUserAnns(v.user_annotations);
    WriteOptExpr(v.discriminant.get());
    w.WriteBool(v.has_discriminant);
    w.WriteWide(v.discriminant_value);
  }
  WriteBuiltinAnns(e.annotations);
  WriteUserAnns(e.user_annotations);
  WriteGenericParams(e.generics);
  WriteUnitRef(e.generic_unit);
  w.WriteVarUint(e.written_fields.size());
  for (const auto& wf : e.written_fields) {
    w.WriteVarUint(wf.size());
    for (const auto& t : wf) {
      WriteType(t);
    }
  }
  if (is_program_owned) {
    WriteEnumRef(e.instance_of);
  }
  w.WriteVarUint(e.instance_args.size());
  for (const auto& ia : e.instance_args) {
    WriteType(ia);
  }
  w.WriteVarUint(e.instance_depth);
  WriteFnRef(e.destructor);
  WriteTargetPreds(e.target_conditions);
  uint16_t flags = 0;
  if (e.ref_enum) {
    flags |= (1u << 0);
  }
  if (e.linear) {
    flags |= (1u << 1);
  }
  if (e.poisoned) {
    flags |= (1u << 2);
  }
  if (e.placeholder) {
    flags |= (1u << 3);
  }
  if (e.unsafe_share) {
    flags |= (1u << 4);
  }
  if (e.unsafe_transfer) {
    flags |= (1u << 5);
  }
  if (e.unsafe_reload_safe) {
    flags |= (1u << 6);
  }
  if (e.not_share) {
    flags |= (1u << 7);
  }
  if (e.not_transfer) {
    flags |= (1u << 8);
  }
  if (e.not_reload_safe) {
    flags |= (1u << 9);
  }
  if (e.not_copy) {
    flags |= (1u << 10);
  }
  if (e.promised_copy) {
    flags |= (1u << 11);
  }
  if (e.promised_plain) {
    flags |= (1u << 12);
  }
  w.WriteU16(flags);
  w.WriteVarInt(e.import_phase);
  w.WriteSpan(e.doc);
  w.WriteVarUint(e.share_needs.size());
  for (const uint8_t x : e.share_needs) {
    w.WriteU8(x);
  }
  w.WriteVarUint(e.transfer_needs.size());
  for (const uint8_t x : e.transfer_needs) {
    w.WriteU8(x);
  }
  w.WriteVarUint(e.reload_safe_needs.size());
  for (const uint8_t x : e.reload_safe_needs) {
    w.WriteU8(x);
  }
  if (e.not_share) {
    w.WriteSpan(e.not_share_span);
  }
  if (e.not_transfer) {
    w.WriteSpan(e.not_transfer_span);
  }
  if (e.not_reload_safe) {
    w.WriteSpan(e.not_reload_safe_span);
  }
  if (e.not_copy) {
    w.WriteSpan(e.not_copy_span);
  }
  if (e.promised_copy) {
    w.WriteSpan(e.promised_copy_span);
    w.WriteVarUint(e.copy_needs.size());
    for (const uint8_t x : e.copy_needs) {
      w.WriteU8(x);
    }
  }
  if (e.promised_plain) {
    w.WriteSpan(e.promised_plain_span);
    w.WriteVarUint(e.plain_needs.size());
    for (const uint8_t x : e.plain_needs) {
      w.WriteU8(x);
    }
  }
  WriteCapFormulas(e.cap_formulas);
}

void AstWriter::WriteAssocType(const AssociatedType& a) {
  w.WriteString(a.name);
  WriteOptType(a.type);
  w.WriteSpan(a.span);
  WriteOptType(a.resolved);
  w.WriteBool(a.ref);
  w.WriteSpan(a.doc);
  w.WriteVarUint(a.head);
  WriteGenericParams(a.bound);
  w.WriteBool(a.bound_resolved);
}

void AstWriter::WriteAssocConst(const AssociatedConst& c) {
  w.WriteString(c.name);
  WriteType(c.type);
  w.WriteSpan(c.span);
  w.WriteSpan(c.doc);
  w.WriteVarUint(c.head);
  WriteOptType(c.resolved);
}

}  // namespace Agni::snapshot_internal
