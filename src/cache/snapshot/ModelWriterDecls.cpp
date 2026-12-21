#include "cache/snapshot/ModelWriter.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/PointerLookup.hpp"
#include "language/Capabilities.hpp"
#include "model/Declarations.hpp"

namespace Agni::snapshot_internal {

void AstWriter::WriteField(const Field& f) {
  w.WriteString(f.m_Name);
  WriteType(f.m_Type);
  w.WriteSpan(f.m_Span);
  w.WriteBool(f.m_PublicSymbol);
  w.WriteBool(f.m_PackageOnly);
  w.WriteSpan(f.m_Doc);
  WriteBuiltinAnns(f.m_Annotations);
  WriteUserAnns(f.m_UserAnnotations);
  w.WriteBool(f.m_HasDefault);
}

void AstWriter::WriteStructure(const Structure& s, bool is_program_owned) {
  if (!s.m_AsyncFn && (!s.m_AsyncSlots.empty() || s.m_AsyncStates != 0)) {
    ok = false;  // a frame layout without its async fn: not an operation type
    return;
  }
  WriteFnRef(s.m_Destructor);
  // `Structure::interface_methods` is persisted in
  // `ProgramTablesBlob::struct_interface_methods` so cross-module stdlib impls
  // (`std.path` -> `StringView impl PathLike`, etc.) survive subset-filtered
  // union-merges.
  if (s.m_Tuple) {
    auto* saved_touched = touched_modules;
    touched_modules =
        nullptr;  // tuple's `generic_unit` is an arbitrary first-creator unit
    if (s.m_GenericUnit && ptrs.unit_to_mod.contains(s.m_GenericUnit)) {
      WriteUnitRef(s.m_GenericUnit);
    } else {
      // Pure-stdlib tuple first created by `units[0]`: serialize empty and let
      // `read_structure` assign `fallback_std_unit`.
      w.WriteString("");
    }
    touched_modules = saved_touched;
  } else {
    WriteUnitRef(s.m_GenericUnit);
  }
  if (is_program_owned) {
    WriteStructRef(s.m_InstanceOf);
  }
  w.WriteVarUint(s.m_InstanceDepth);
  WriteFnRef(s.m_Closure);
  // G5.0: an async fn's operation type: its fn and the frame the async
  // transform laid out (slot value / flag = field indices; flag 0 = none, else
  // index + 1).
  WriteFnRef(s.m_AsyncFn);
  w.WriteVarUint(s.m_AsyncStates);
  w.WriteVarUint(s.m_AsyncSlots.size());
  for (const auto& slot : s.m_AsyncSlots) {
    w.LocalSym(slot.m_Symbol);
    w.WriteVarUint(slot.m_Value);
    w.WriteVarUint(slot.m_Flag == SIZE_MAX ? 0 : uint64_t{slot.m_Flag} + 1);
  }
  w.WriteSpan(s.m_Span);
  w.WriteSpan(s.m_Doc);
  w.WriteVarUint(s.m_Fields.size());
  for (const auto& fld : s.m_Fields) {
    WriteField(fld);
  }
  WriteGenericParams(s.m_Generics);
  w.WriteVarUint(s.m_WrittenFields.size());
  for (const auto& wf : s.m_WrittenFields) {
    WriteType(wf);
  }
  w.WriteVarUint(s.m_InstanceArgs.size());
  for (const auto& ia : s.m_InstanceArgs) {
    WriteType(ia);
  }
  WriteTargetPreds(s.m_TargetConditions);
  WriteBuiltinAnns(s.m_Annotations);
  WriteUserAnns(s.m_UserAnnotations);
  w.WriteU8(s.m_MetaAnnotationTargets);
  w.WriteVarUint(s.m_CEnumMembers.size());
  for (const auto& m : s.m_CEnumMembers) {
    w.WriteString(m.m_Name);
    w.WriteString(m.m_Value);
    w.WriteSpan(m.m_Span);
  }
  w.WriteVarUint(s.m_LinearConsumers.size());
  for (const auto& lc : s.m_LinearConsumers) {
    w.WriteString(lc);
  }
  w.WriteString(s.m_Name);
  w.WriteString(s.m_ModuleName);
  WriteType(s.m_Type);
  uint32_t flags = 0;
  auto set_bit = [&](unsigned bit, bool v) {
    if (v) {
      flags |= (uint32_t{1} << bit);
    }
  };
  set_bit(0, s.m_PublicSymbol);
  set_bit(1, s.m_Poisoned);
  set_bit(2, s.m_Placeholder);
  set_bit(3, s.m_CLayout);
  set_bit(4, s.m_Reflect);
  set_bit(5, s.m_CUnion);
  set_bit(6, s.m_RefStruct);
  set_bit(7, s.m_Tuple);
  set_bit(8, s.m_Linear);
  set_bit(9, s.m_ClosureMutable);
  set_bit(10, s.m_ClosureOnce);
  set_bit(11, s.m_Distinct);
  set_bit(12, s.m_CEnum);
  set_bit(13, s.m_COpaque);
  set_bit(14, s.m_UnsafeShare);
  set_bit(15, s.m_UnsafeTransfer);
  set_bit(16, s.m_UnsafeReloadSafe);
  set_bit(17, s.m_NotShare);
  set_bit(18, s.m_NotTransfer);
  set_bit(19, s.m_NotReloadSafe);
  set_bit(20, s.m_NotCopy);
  set_bit(21, s.m_PromisedCopy);
  set_bit(22, s.m_PromisedPlain);
  w.WriteVarUint(flags);
  w.WriteVarUint(s.m_ShareNeeds.size());
  for (const uint8_t x : s.m_ShareNeeds) {
    w.WriteU8(x);
  }
  w.WriteVarUint(s.m_TransferNeeds.size());
  for (const uint8_t x : s.m_TransferNeeds) {
    w.WriteU8(x);
  }
  w.WriteVarUint(s.m_ReloadSafeNeeds.size());
  for (const uint8_t x : s.m_ReloadSafeNeeds) {
    w.WriteU8(x);
  }
  if (s.m_NotShare) {
    w.WriteSpan(s.m_NotShareSpan);
  }
  if (s.m_NotTransfer) {
    w.WriteSpan(s.m_NotTransferSpan);
  }
  if (s.m_NotReloadSafe) {
    w.WriteSpan(s.m_NotReloadSafeSpan);
  }
  if (s.m_NotCopy) {
    w.WriteSpan(s.m_NotCopySpan);
  }
  if (s.m_PromisedCopy) {
    w.WriteSpan(s.m_PromisedCopySpan);
    w.WriteVarUint(s.m_CopyNeeds.size());
    for (const uint8_t x : s.m_CopyNeeds) {
      w.WriteU8(x);
    }
  }
  if (s.m_PromisedPlain) {
    w.WriteSpan(s.m_PromisedPlainSpan);
    w.WriteVarUint(s.m_PlainNeeds.size());
    for (const uint8_t x : s.m_PlainNeeds) {
      w.WriteU8(x);
    }
  }
  WriteCapFormulas(s.m_CapFormulas);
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
  w.WriteString(e.m_Name);
  w.WriteString(override_module_name ? *override_module_name : e.m_ModuleName);
  WriteType(e.m_Type);
  w.WriteSpan(e.m_Span);
  w.WriteBool(e.m_PublicSymbol);
  WriteOptType(e.m_ReprType);
  w.WriteSpan(e.m_ReprSpan);
  w.WriteVarUint(e.m_Variants.size());
  for (const auto& v : e.m_Variants) {
    w.WriteString(v.m_Name);
    w.WriteSpan(v.m_Span);
    w.WriteVarUint(v.m_Fields.size());
    for (const auto& f : v.m_Fields) {
      WriteField(f);
    }
    w.WriteSpan(v.m_Doc);
    w.WriteBool(v.m_Wraps);
    WriteTargetPreds(v.m_TargetConditions);
    w.WriteBool(v.m_Inactive);
    WriteUserAnns(v.m_UserAnnotations);
    WriteOptExpr(v.m_Discriminant.get());
    w.WriteBool(v.m_HasDiscriminant);
    w.WriteWide(v.m_DiscriminantValue);
  }
  WriteBuiltinAnns(e.m_Annotations);
  WriteUserAnns(e.m_UserAnnotations);
  WriteGenericParams(e.m_Generics);
  WriteUnitRef(e.m_GenericUnit);
  w.WriteVarUint(e.m_WrittenFields.size());
  for (const auto& wf : e.m_WrittenFields) {
    w.WriteVarUint(wf.size());
    for (const auto& t : wf) {
      WriteType(t);
    }
  }
  if (is_program_owned) {
    WriteEnumRef(e.m_InstanceOf);
  }
  w.WriteVarUint(e.m_InstanceArgs.size());
  for (const auto& ia : e.m_InstanceArgs) {
    WriteType(ia);
  }
  w.WriteVarUint(e.m_InstanceDepth);
  WriteFnRef(e.m_Destructor);
  WriteTargetPreds(e.m_TargetConditions);
  uint16_t flags = 0;
  if (e.m_RefEnum) {
    flags |= (1u << 0);
  }
  if (e.m_Linear) {
    flags |= (1u << 1);
  }
  if (e.m_Poisoned) {
    flags |= (1u << 2);
  }
  if (e.m_Placeholder) {
    flags |= (1u << 3);
  }
  if (e.m_UnsafeShare) {
    flags |= (1u << 4);
  }
  if (e.m_UnsafeTransfer) {
    flags |= (1u << 5);
  }
  if (e.m_UnsafeReloadSafe) {
    flags |= (1u << 6);
  }
  if (e.m_NotShare) {
    flags |= (1u << 7);
  }
  if (e.m_NotTransfer) {
    flags |= (1u << 8);
  }
  if (e.m_NotReloadSafe) {
    flags |= (1u << 9);
  }
  if (e.m_NotCopy) {
    flags |= (1u << 10);
  }
  if (e.m_PromisedCopy) {
    flags |= (1u << 11);
  }
  if (e.m_PromisedPlain) {
    flags |= (1u << 12);
  }
  w.WriteU16(flags);
  w.WriteVarInt(e.m_ImportPhase);
  w.WriteSpan(e.m_Doc);
  w.WriteVarUint(e.m_ShareNeeds.size());
  for (const uint8_t x : e.m_ShareNeeds) {
    w.WriteU8(x);
  }
  w.WriteVarUint(e.m_TransferNeeds.size());
  for (const uint8_t x : e.m_TransferNeeds) {
    w.WriteU8(x);
  }
  w.WriteVarUint(e.m_ReloadSafeNeeds.size());
  for (const uint8_t x : e.m_ReloadSafeNeeds) {
    w.WriteU8(x);
  }
  if (e.m_NotShare) {
    w.WriteSpan(e.m_NotShareSpan);
  }
  if (e.m_NotTransfer) {
    w.WriteSpan(e.m_NotTransferSpan);
  }
  if (e.m_NotReloadSafe) {
    w.WriteSpan(e.m_NotReloadSafeSpan);
  }
  if (e.m_NotCopy) {
    w.WriteSpan(e.m_NotCopySpan);
  }
  if (e.m_PromisedCopy) {
    w.WriteSpan(e.m_PromisedCopySpan);
    w.WriteVarUint(e.m_CopyNeeds.size());
    for (const uint8_t x : e.m_CopyNeeds) {
      w.WriteU8(x);
    }
  }
  if (e.m_PromisedPlain) {
    w.WriteSpan(e.m_PromisedPlainSpan);
    w.WriteVarUint(e.m_PlainNeeds.size());
    for (const uint8_t x : e.m_PlainNeeds) {
      w.WriteU8(x);
    }
  }
  WriteCapFormulas(e.m_CapFormulas);
}

void AstWriter::WriteAssocType(const AssociatedType& a) {
  w.WriteString(a.m_Name);
  WriteOptType(a.m_Type);
  w.WriteSpan(a.m_Span);
  WriteOptType(a.m_Resolved);
  w.WriteBool(a.m_Ref);
  w.WriteSpan(a.m_Doc);
  w.WriteVarUint(a.m_Head);
  WriteGenericParams(a.m_Bound);
  w.WriteBool(a.m_BoundResolved);
}

void AstWriter::WriteAssocConst(const AssociatedConst& c) {
  w.WriteString(c.m_Name);
  WriteType(c.m_Type);
  w.WriteSpan(c.m_Span);
  w.WriteSpan(c.m_Doc);
  w.WriteVarUint(c.m_Head);
  WriteOptType(c.m_Resolved);
}

}  // namespace Agni::snapshot_internal
