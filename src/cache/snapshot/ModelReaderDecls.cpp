#include "cache/snapshot/ModelReader.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/Format.hpp"
#include "cache/snapshot/References.hpp"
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
  return type.m_Form == Type::Form::Named && type.m_Name == name;
}
}  // namespace

void AstReader::ReadField(Field& f) {
  f.m_Name = r.ReadString();
  ReadType(f.m_Type, false);
  f.m_Span = r.ReadSpan();
  f.m_PublicSymbol = r.ReadBool();
  f.m_PackageOnly = r.ReadBool();
  f.m_Doc = r.ReadSpan();
  ReadBuiltinAnns(f.m_Annotations);
  ReadUserAnns(f.m_UserAnnotations);
  f.m_HasDefault = r.ReadBool();
}

void AstReader::ReadStructure(Structure& s, bool is_program_owned,
                              size_t struct_idx, Unit* fallback_std_unit) {
  auto dtor = ReadFnRef();
  if (dtor.kind != 0) {
    if (fixups) {
      fixups->struct_destructors.push_back({struct_idx, std::move(dtor)});
    } else {
      s.m_Destructor = ResolveFn(dtor);
      if (!s.m_Destructor) {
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
      s.m_GenericUnit = ResolveUnit(gunit);
      if (!s.m_GenericUnit && fallback_std_unit) {
        s.m_GenericUnit = fallback_std_unit;
      }
      if (!s.m_GenericUnit) {
        r.Fail();
        return;
      }
    }
  } else if (!fixups && fallback_std_unit) {
    s.m_GenericUnit = fallback_std_unit;
  }
  if (is_program_owned) {
    auto inst_of = ReadStructRef();
    if (!inst_of.module_name.empty()) {
      s.m_InstanceOf = ResolveStruct(inst_of);
      if (!s.m_InstanceOf) {
        r.Fail();
        return;
      }
    }
  }
  s.m_InstanceDepth = static_cast<size_t>(r.ReadVarUint());
  auto cl = ReadFnRef();
  if (cl.kind != 0) {
    if (fixups) {
      fixups->struct_closures.push_back({struct_idx, std::move(cl)});
    } else {
      s.m_Closure = ResolveFn(cl);
      if (!s.m_Closure) {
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
    s.m_AsyncFn = ResolveFn(afn);
    if (!s.m_AsyncFn || !s.m_AsyncFn->m_AsyncFunction) {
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
    s.m_AsyncStates = static_cast<size_t>(states);
  }
  {
    // Each slot is >= 3 bytes (three varints).
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    if ((n != 0 || s.m_AsyncStates != 0) && !s.m_AsyncFn) {
      r.Fail();
      return;
    }
    s.m_AsyncSlots.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& slot = s.m_AsyncSlots[i];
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
      slot.m_Symbol = static_cast<int>(symbol);
      slot.m_Value = static_cast<size_t>(value);
      slot.m_Flag = flag == 0 ? SIZE_MAX : static_cast<size_t>(flag - 1);
    }
  }
  s.m_Span = r.ReadSpan();
  s.m_Doc = r.ReadSpan();
  {
    const size_t n = r.Count(kMaxVecItems, 4);
    if (r.failed_) {
      return;
    }
    s.m_Fields.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadField(s.m_Fields[i]);
    }
  }
  // Lowering indexes the frame's fields by slot: every slot names a field, a
  // laid-out frame starts with its `$state` u32, and a drop flag is a bool
  // (G5.0). (A generic fn's template op is never laid out: no slots, fields =
  // its parameters.)
  if (!s.m_AsyncSlots.empty() &&
      (s.m_Fields.empty() || s.m_Fields[0].m_Name != "$state" ||
       !NamedAs(s.m_Fields[0].m_Type, "u32"))) {
    r.Fail();
    return;
  }
  for (const auto& slot : s.m_AsyncSlots) {
    if (slot.m_Value == 0 || slot.m_Value >= s.m_Fields.size() ||
        (slot.m_Flag != SIZE_MAX &&
         (slot.m_Flag == 0 || slot.m_Flag >= s.m_Fields.size() ||
          !NamedAs(s.m_Fields[slot.m_Flag].m_Type, "bool")))) {
      r.Fail();
      return;
    }
  }
  ReadGenericParams(s.m_Generics);
  {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    s.m_WrittenFields.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadType(s.m_WrittenFields[i], false);
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    s.m_InstanceArgs.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadType(s.m_InstanceArgs[i], false);
    }
  }
  ReadTargetPreds(s.m_TargetConditions);
  ReadBuiltinAnns(s.m_Annotations);
  ReadUserAnns(s.m_UserAnnotations);
  s.m_MetaAnnotationTargets = r.ReadU8();
  {
    const size_t n = r.Count(kMaxVecItems, 4);
    if (r.failed_) {
      return;
    }
    s.m_CEnumMembers.resize(n);
    for (size_t i = 0; i < n; ++i) {
      s.m_CEnumMembers[i].m_Name = r.ReadString();
      s.m_CEnumMembers[i].m_Value = r.ReadString();
      s.m_CEnumMembers[i].m_Span = r.ReadSpan();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    s.m_LinearConsumers.resize(n);
    for (size_t i = 0; i < n; ++i) {
      s.m_LinearConsumers[i] = r.ReadString();
    }
  }
  s.m_Name = r.ReadString();
  s.m_ModuleName = r.ReadString();
  ReadType(s.m_Type, true);
  const uint32_t flags = static_cast<uint32_t>(r.ReadVarUint());
  s.m_PublicSymbol = (flags & (1u << 0)) != 0;
  s.m_Poisoned = (flags & (1u << 1)) != 0;
  s.m_Placeholder = (flags & (1u << 2)) != 0;
  s.m_CLayout = (flags & (1u << 3)) != 0;
  s.m_Reflect = (flags & (1u << 4)) != 0;
  s.m_CUnion = (flags & (1u << 5)) != 0;
  s.m_RefStruct = (flags & (1u << 6)) != 0;
  s.m_Tuple = (flags & (1u << 7)) != 0;
  s.m_Linear = (flags & (1u << 8)) != 0;
  s.m_ClosureMutable = (flags & (1u << 9)) != 0;
  s.m_ClosureOnce = (flags & (1u << 10)) != 0;
  s.m_Distinct = (flags & (1u << 11)) != 0;
  s.m_CEnum = (flags & (1u << 12)) != 0;
  s.m_COpaque = (flags & (1u << 13)) != 0;
  s.m_UnsafeShare = (flags & (1u << 14)) != 0;
  s.m_UnsafeTransfer = (flags & (1u << 15)) != 0;
  s.m_UnsafeReloadSafe = (flags & (1u << 16)) != 0;
  s.m_NotShare = (flags & (1u << 17)) != 0;
  s.m_NotTransfer = (flags & (1u << 18)) != 0;
  s.m_NotReloadSafe = (flags & (1u << 19)) != 0;
  s.m_NotCopy = (flags & (1u << 20)) != 0;
  s.m_PromisedCopy = (flags & (1u << 21)) != 0;
  s.m_PromisedPlain = (flags & (1u << 22)) != 0;
  s.m_RootMade = false;
  s.m_NonRootUsed = true;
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
  read_u8_vec(s.m_ShareNeeds);
  read_u8_vec(s.m_TransferNeeds);
  read_u8_vec(s.m_ReloadSafeNeeds);
  if (s.m_NotShare) {
    s.m_NotShareSpan = r.ReadSpan();
  }
  if (s.m_NotTransfer) {
    s.m_NotTransferSpan = r.ReadSpan();
  }
  if (s.m_NotReloadSafe) {
    s.m_NotReloadSafeSpan = r.ReadSpan();
  }
  if (s.m_NotCopy) {
    s.m_NotCopySpan = r.ReadSpan();
  }
  if (s.m_PromisedCopy) {
    s.m_PromisedCopySpan = r.ReadSpan();
    read_u8_vec(s.m_CopyNeeds);
    if (!s.m_CopyNeeds.empty() && s.m_CopyNeeds.size() > s.m_Generics.size()) {
      r.Fail();
      return;
    }
  }
  if (s.m_PromisedPlain) {
    s.m_PromisedPlainSpan = r.ReadSpan();
    read_u8_vec(s.m_PlainNeeds);
    if (!s.m_PlainNeeds.empty() && s.m_PlainNeeds.size() > s.m_Generics.size()) {
      r.Fail();
      return;
    }
  }
  ReadCapFormulas(s.m_CapFormulas, s.m_Generics.size());
  s.m_SnapshotHydrated = true;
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
  e.m_Name = r.ReadString();
  e.m_ModuleName = r.ReadString();
  ReadType(e.m_Type, true);
  e.m_Span = r.ReadSpan();
  e.m_PublicSymbol = r.ReadBool();
  ReadOptType(e.m_ReprType);
  e.m_ReprSpan = r.ReadSpan();
  {
    const size_t n = r.Count(kMaxVecItems, 4);
    if (r.failed_) {
      return;
    }
    e.m_Variants.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& v = e.m_Variants[i];
      v.m_Name = r.ReadString();
      v.m_Span = r.ReadSpan();
      const size_t fn = r.Count(kMaxVecItems, 4);
      if (r.failed_) {
        return;
      }
      v.m_Fields.resize(fn);
      for (size_t j = 0; j < fn; ++j) {
        ReadField(v.m_Fields[j]);
      }
      v.m_Doc = r.ReadSpan();
      v.m_Wraps = r.ReadBool();
      ReadTargetPreds(v.m_TargetConditions);
      v.m_Inactive = r.ReadBool();
      ReadUserAnns(v.m_UserAnnotations);
      if (auto ex = [&] {
            AstArenaPauseGuard pause;
            return ReadOptExpr();
          }()) {
        v.m_Discriminant = ToSharedExpr(std::move(ex));
      }
      v.m_HasDiscriminant = r.ReadBool();
      v.m_DiscriminantValue = r.ReadWide();
    }
  }
  ReadBuiltinAnns(e.m_Annotations);
  ReadUserAnns(e.m_UserAnnotations);
  ReadGenericParams(e.m_Generics);
  auto gunit = ReadUnitRef();
  if (!gunit.module_name.empty()) {
    if (fixups) {
      fixups->enum_generic_units.push_back({enum_idx, std::move(gunit)});
    } else {
      e.m_GenericUnit = ResolveUnit(gunit);
      if (!e.m_GenericUnit) {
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
    e.m_WrittenFields.resize(n);
    for (size_t i = 0; i < n; ++i) {
      const size_t fn = r.Count(kMaxVecItems, 3);
      if (r.failed_) {
        return;
      }
      e.m_WrittenFields[i].resize(fn);
      for (size_t j = 0; j < fn; ++j) {
        ReadType(e.m_WrittenFields[i][j], false);
      }
    }
  }
  if (is_program_owned) {
    auto inst_of = ReadEnumRef();
    if (!inst_of.module_name.empty()) {
      e.m_InstanceOf = ResolveEnum(inst_of);
      if (!e.m_InstanceOf) {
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
    e.m_InstanceArgs.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadType(e.m_InstanceArgs[i], false);
    }
  }
  e.m_InstanceDepth = static_cast<size_t>(r.ReadVarUint());
  auto dtor = ReadFnRef();
  if (dtor.kind != 0) {
    if (fixups) {
      fixups->enum_destructors.push_back({enum_idx, std::move(dtor)});
    } else {
      e.m_Destructor = ResolveFn(dtor);
      if (!e.m_Destructor) {
        r.Fail();
        return;
      }
    }
  }
  ReadTargetPreds(e.m_TargetConditions);
  const uint16_t flags = r.ReadU16();
  e.m_RefEnum = (flags & (1u << 0)) != 0;
  e.m_Linear = (flags & (1u << 1)) != 0;
  e.m_Poisoned = (flags & (1u << 2)) != 0;
  e.m_Placeholder = (flags & (1u << 3)) != 0;
  e.m_UnsafeShare = (flags & (1u << 4)) != 0;
  e.m_UnsafeTransfer = (flags & (1u << 5)) != 0;
  e.m_UnsafeReloadSafe = (flags & (1u << 6)) != 0;
  e.m_NotShare = (flags & (1u << 7)) != 0;
  e.m_NotTransfer = (flags & (1u << 8)) != 0;
  e.m_NotReloadSafe = (flags & (1u << 9)) != 0;
  e.m_NotCopy = (flags & (1u << 10)) != 0;
  e.m_PromisedCopy = (flags & (1u << 11)) != 0;
  e.m_PromisedPlain = (flags & (1u << 12)) != 0;
  e.m_RootMade = false;
  e.m_NonRootUsed = true;
  e.m_ImportPhase = static_cast<int>(r.ReadVarInt());
  e.m_Reclaim = false;
  e.m_RootSeen = false;
  e.m_PostCheckOnly = false;
  e.m_Doc = r.ReadSpan();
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
  read_u8_vec(e.m_ShareNeeds);
  read_u8_vec(e.m_TransferNeeds);
  read_u8_vec(e.m_ReloadSafeNeeds);
  if (e.m_NotShare) {
    e.m_NotShareSpan = r.ReadSpan();
  }
  if (e.m_NotTransfer) {
    e.m_NotTransferSpan = r.ReadSpan();
  }
  if (e.m_NotReloadSafe) {
    e.m_NotReloadSafeSpan = r.ReadSpan();
  }
  if (e.m_NotCopy) {
    e.m_NotCopySpan = r.ReadSpan();
  }
  if (e.m_PromisedCopy) {
    e.m_PromisedCopySpan = r.ReadSpan();
    read_u8_vec(e.m_CopyNeeds);
    if (!e.m_CopyNeeds.empty() && e.m_CopyNeeds.size() > e.m_Generics.size()) {
      r.Fail();
      return;
    }
  }
  if (e.m_PromisedPlain) {
    e.m_PromisedPlainSpan = r.ReadSpan();
    read_u8_vec(e.m_PlainNeeds);
    if (!e.m_PlainNeeds.empty() && e.m_PlainNeeds.size() > e.m_Generics.size()) {
      r.Fail();
      return;
    }
  }
  ReadCapFormulas(e.m_CapFormulas, e.m_Generics.size());
  e.m_SnapshotHydrated = true;
}

void AstReader::ReadAssocType(AssociatedType& a) {
  a.m_Name = r.ReadString();
  ReadOptType(a.m_Type);
  a.m_Span = r.ReadSpan();
  ReadOptType(a.m_Resolved);
  a.m_Ref = r.ReadBool();
  a.m_Doc = r.ReadSpan();
  a.m_Head = static_cast<size_t>(r.ReadVarUint());
  ReadGenericParams(a.m_Bound);
  a.m_BoundResolved = r.ReadBool();
}

void AstReader::ReadAssocConst(AssociatedConst& c) {
  c.m_Name = r.ReadString();
  ReadType(c.m_Type, false);
  c.m_Span = r.ReadSpan();
  c.m_Doc = r.ReadSpan();
  c.m_Head = static_cast<size_t>(r.ReadVarUint());
  ReadOptType(c.m_Resolved);
}

}  // namespace Agni::snapshot_internal
