#include "cache/snapshot/ModelReader.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "base/StringHash.hpp"
#include "cache/snapshot/ModelReaderInternal.hpp"
#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/Format.hpp"
#include "cache/snapshot/References.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "source/Span.hpp"

namespace Agni::snapshot_internal {

// A live unit's function named by `ref` (kind 1 / 2 / 3), else null. Kind 3 =
// the poll of `module.functions[fn_idx]` (G5.0), attached by hydration before
// any ref resolves.
Function* ResolveUnitFn(Unit& u, const SnapFnRef& ref) {
  if (ref.kind == 1) {
    return ref.fn_idx < u.m_Module.m_Functions.size()
               ? &u.m_Module.m_Functions[ref.fn_idx]
               : nullptr;
  }
  if (ref.kind == 2) {
    return ref.fn_idx < u.m_Module.m_SynthesizedMethods.size()
               ? u.m_Module.m_SynthesizedMethods[ref.fn_idx].get()
               : nullptr;
  }
  if (ref.kind == 3) {
    return ref.fn_idx < u.m_Module.m_Functions.size()
               ? u.m_Module.m_Functions[ref.fn_idx].m_AsyncPoll
               : nullptr;
  }
  return nullptr;
}

SnapUnitRef AstReader::ReadUnitRef() { return SnapUnitRef{r.ReadString()}; }

SnapIfaceRef AstReader::ReadIfaceRef() {
  const uint8_t present = r.ReadU8();
  if (r.failed_ || present == 0) {
    return {};
  }
  if (present != 1) {
    r.Fail();
    return {};
  }
  SnapIfaceRef ref;
  ref.module_name = r.ReadString();
  ref.iface_idx = static_cast<uint32_t>(r.ReadVarUint());
  return ref;
}

SnapFnRef AstReader::ReadFnRef(bool* wrapped) {
  auto kind = r.ReadU8();
  if (kind == 4 && wrapped) {
    *wrapped = true;
    kind = r.ReadU8();
    if (kind == 0) {
      r.Fail();
    }
  }
  if (r.failed_ || kind == 0) {
    return {};
  }
  if (kind != 1 && kind != 2 && kind != 3) {
    r.Fail();
    return {};
  }
  SnapFnRef ref;
  ref.kind = kind;
  ref.module_name = r.ReadString();
  ref.fn_idx = static_cast<uint32_t>(r.ReadVarUint());
  return ref;
}

SnapStructRef AstReader::ReadStructRef() {
  const uint8_t present = r.ReadU8();
  if (r.failed_ || present == 0) {
    return {};
  }
  if (present != 1 && present != 2) {
    r.Fail();
    return {};
  }
  SnapStructRef ref;
  ref.module_name = r.ReadString();
  if (present == 2) {
    ref.env_name = r.ReadString();
    if (!r.failed_ && (ref.module_name.empty() || ref.env_name.empty())) {
      r.Fail();
    }
    return ref;
  }
  ref.struct_idx = static_cast<uint32_t>(r.ReadVarUint());
  return ref;
}

SnapEnumRef AstReader::ReadEnumRef() {
  const uint8_t present = r.ReadU8();
  if (r.failed_ || present == 0) {
    return {};
  }
  if (present != 1) {
    r.Fail();
    return {};
  }
  SnapEnumRef ref;
  ref.module_name = r.ReadString();
  ref.enum_idx = static_cast<uint32_t>(r.ReadVarUint());
  return ref;
}

SnapConstRef AstReader::ReadConstRef() {
  const uint8_t present = r.ReadU8();
  if (r.failed_ || present == 0) {
    return {};
  }
  if (present != 1) {
    r.Fail();
    return {};
  }
  SnapConstRef ref;
  ref.module_name = r.ReadString();
  ref.const_idx = static_cast<uint32_t>(r.ReadVarUint());
  return ref;
}

Unit* AstReader::ResolveUnit(const SnapUnitRef& ref) const {
  if (ref.module_name.empty() || !live_by_mod || !live_program) {
    return nullptr;
  }
  const auto it = live_by_mod->find(ref.module_name);
  if (it == live_by_mod->end()) {
    return nullptr;
  }
  return live_program->m_Units[it->second].get();
}

std::pair<Unit*, const Interface*> AstReader::ResolveIface(
    const SnapIfaceRef& ref) const {
  if (ref.module_name.empty() || !live_by_mod || !live_program) {
    return {nullptr, nullptr};
  }
  const auto it = live_by_mod->find(ref.module_name);
  if (it == live_by_mod->end()) {
    return {nullptr, nullptr};
  }
  Unit* u = live_program->m_Units[it->second].get();
  if (ref.iface_idx >= u->m_Module.m_Interfaces.size()) {
    return {nullptr, nullptr};
  }
  return {u, &u->m_Module.m_Interfaces[ref.iface_idx]};
}

Function* AstReader::ResolveFn(const SnapFnRef& ref) const {
  if (ref.kind == 0 || ref.module_name.empty() || !live_by_mod ||
      !live_program) {
    return nullptr;
  }
  const auto it = live_by_mod->find(ref.module_name);
  if (it == live_by_mod->end()) {
    return nullptr;
  }
  Unit* u = live_program->m_Units[it->second].get();
  return ResolveUnitFn(*u, ref);
}

const Structure* AstReader::ResolveStruct(const SnapStructRef& ref) const {
  if (ref.module_name.empty() || !live_by_mod || !live_program) {
    return nullptr;
  }
  const auto it = live_by_mod->find(ref.module_name);
  if (it == live_by_mod->end()) {
    return nullptr;
  }
  if (!ref.env_name.empty()) {
    // A closure env template hydrated from `closure_environments` (decoded
    // first): only a non-instance env of the named module resolves.
    const auto found = live_program->m_Structures->find(ref.env_name);
    if (found == live_program->m_Structures->end()) {
      return nullptr;
    }
    const Structure* env = found->second;
    return env && (env->m_Closure || env->m_AsyncFn) && !env->m_InstanceOf &&
                   env->m_ModuleName == ref.module_name
               ? env
               : nullptr;
  }
  const Unit& u = *live_program->m_Units[it->second];
  return ref.struct_idx < u.m_Module.m_Structures.size()
             ? &u.m_Module.m_Structures[ref.struct_idx]
             : nullptr;
}

const Enumeration* AstReader::ResolveEnum(const SnapEnumRef& ref) const {
  if (ref.module_name.empty() || !live_by_mod || !live_program) {
    return nullptr;
  }
  const auto it = live_by_mod->find(ref.module_name);
  if (it == live_by_mod->end()) {
    return nullptr;
  }
  const Unit& u = *live_program->m_Units[it->second];
  return ref.enum_idx < u.m_Module.m_Enumerations.size()
             ? &u.m_Module.m_Enumerations[ref.enum_idx]
             : nullptr;
}

const Constant* AstReader::ResolveConst(const SnapConstRef& ref) const {
  if (ref.module_name.empty() || !live_by_mod || !live_program) {
    return nullptr;
  }
  const auto it = live_by_mod->find(ref.module_name);
  if (it == live_by_mod->end()) {
    return nullptr;
  }
  const Unit& u = *live_program->m_Units[it->second];
  return ref.const_idx < u.m_Module.m_Constants.size()
             ? &u.m_Module.m_Constants[ref.const_idx]
             : nullptr;
}

void AstReader::ReadTargetPred(TargetPredicate& p) {
  const DepthGuard dg(r);
  if (!dg.ok) {
    return;
  }
  const uint8_t k = r.ReadU8();
  if (k > static_cast<uint8_t>(TargetPredicate::Kind::Not)) {
    r.Fail();
    return;
  }
  p.m_Kind = static_cast<TargetPredicate::Kind>(k);
  p.m_Predicate = r.ReadString();
  p.m_Value = r.ReadString();
  p.m_Span = r.ReadSpan();
  const size_t n = r.Count(kMaxVecItems, 4);
  if (r.failed_) {
    return;
  }
  p.m_Children.resize(n);
  for (size_t i = 0; i < n; ++i) {
    ReadTargetPred(p.m_Children[i]);
    if (r.failed_) {
      return;
    }
  }
}

void AstReader::ReadTargetPreds(std::vector<TargetPredicate>& v) {
  const size_t n = r.Count(kMaxVecItems, 4);
  if (r.failed_) {
    return;
  }
  v.resize(n);
  for (size_t i = 0; i < n; ++i) {
    ReadTargetPred(v[i]);
    if (r.failed_) {
      return;
    }
  }
}

void AstReader::ReadBuiltinAnn(BuiltinAnnotation& a) {
  a.m_Space = r.ReadString();
  a.m_Name = r.ReadString();
  if (r.ReadBool()) {
    a.m_Number = static_cast<unsigned long long>(r.ReadVarUint());
  }
  if (r.ReadBool()) {
    a.m_Text = r.ReadString();
  }
  a.m_Span = r.ReadSpan();
  const size_t n = r.Count(kMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  a.m_MoreTexts.resize(n);
  for (size_t i = 0; i < n; ++i) {
    a.m_MoreTexts[i] = r.ReadString();
  }
  if (r.ReadBool()) {
    a.m_Constant = r.ReadString();
  }
  a.m_ConstantSpan = r.ReadSpan();
}

void AstReader::ReadBuiltinAnns(std::vector<BuiltinAnnotation>& v) {
  const size_t n = r.Count(kMaxVecItems, 4);
  if (r.failed_) {
    return;
  }
  v.resize(n);
  for (size_t i = 0; i < n; ++i) {
    ReadBuiltinAnn(v[i]);
    if (r.failed_) {
      return;
    }
  }
}

void AstReader::ReadUserAnn(UserAnnotation& u) {
  u.m_Path = r.ReadString();
  const size_t n = r.Count(kMaxVecItems, 2);
  if (r.failed_) {
    return;
  }
  u.m_SegmentSpans.resize(n);
  for (size_t i = 0; i < n; ++i) {
    u.m_SegmentSpans[i] = r.ReadSpan();
  }
  u.m_PathSpan = r.ReadSpan();
  u.m_Span = r.ReadSpan();
  if (auto e = [&] {
        AstArenaPauseGuard pause;
        return ReadOptExpr();
      }()) {
    u.m_Init = ToSharedExpr(std::move(e));
  }
  u.m_ResolvedStruct = r.ReadString();
  u.m_CanonicalValue = r.ReadString();
  u.m_DisplayValue = r.ReadString();
  if (auto e = [&] {
        AstArenaPauseGuard pause;
        return ReadOptExpr();
      }()) {
    u.m_Evaluated = ToSharedExpr(std::move(e));
  }
}

void AstReader::ReadUserAnns(std::vector<UserAnnotation>& v) {
  const size_t n = r.Count(kMaxVecItems, 4);
  if (r.failed_) {
    return;
  }
  v.resize(n);
  for (size_t i = 0; i < n; ++i) {
    ReadUserAnn(v[i]);
    if (r.failed_) {
      return;
    }
  }
}

void AstReader::ReadUnitBlob(Module& m, std::vector<Span>& inactive_spans) {
  m.m_Name = r.ReadString();
  m.m_Doc = r.ReadSpan();
  m.m_Inactive = r.ReadBool();
  ReadTargetPreds(m.m_TargetConditions);
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    m.m_ConditionInputs.resize(n);
    for (size_t i = 0; i < n; ++i) {
      m.m_ConditionInputs[i] = r.ReadString();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 2);
    if (r.failed_) {
      return;
    }
    inactive_spans.resize(n);
    for (size_t i = 0; i < n; ++i) {
      inactive_spans[i] = r.ReadSpan();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    if (fixups) {
      fixups->implicit_import_modules.resize(n);
      for (size_t i = 0; i < n; ++i) {
        fixups->implicit_import_modules[i] = r.ReadString();
      }
    } else {
      for (size_t i = 0; i < n; ++i) {
        (void)r.ReadString();
      }
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 4);
    if (r.failed_) {
      return;
    }
    m.m_Imports.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& imp = m.m_Imports[i];
      imp.m_Path = r.ReadString();
      imp.m_Alias = r.ReadString();
      imp.m_Span = r.ReadSpan();
      ReadTargetPreds(imp.m_TargetConditions);
      imp.m_PublicSymbol = r.ReadBool();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    m.m_StdOnly.resize(n);
    for (size_t i = 0; i < n; ++i) {
      m.m_StdOnly[i].first = r.ReadString();
      m.m_StdOnly[i].second = r.ReadSpan();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    m.m_PkgOnly.resize(n);
    for (size_t i = 0; i < n; ++i) {
      m.m_PkgOnly[i].first = r.ReadString();
      m.m_PkgOnly[i].second = r.ReadSpan();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    m.m_Structures.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadStructure(m.m_Structures[i], false, i);
      if (r.failed_) {
        return;
      }
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    m.m_Enumerations.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadEnumeration(m.m_Enumerations[i], false, i);
      if (r.failed_) {
        return;
      }
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    m.m_Interfaces.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& iface = m.m_Interfaces[i];
      iface.m_Name = r.ReadString();
      iface.m_ModuleName = r.ReadString();
      iface.m_Span = r.ReadSpan();
      iface.m_PublicSymbol = r.ReadBool();
      ReadGenericParams(iface.m_Generics);
      const size_t rn = r.Count(kMaxVecItems, 8);
      if (r.failed_) {
        return;
      }
      iface.m_Requirements.resize(rn);
      for (size_t j = 0; j < rn; ++j) {
        ReadFunction(iface.m_Requirements[j]);
        if (r.failed_) {
          return;
        }
      }
      const size_t tn = r.Count(kMaxVecItems, 4);
      if (r.failed_) {
        return;
      }
      iface.m_Types.resize(tn);
      for (size_t j = 0; j < tn; ++j) {
        ReadAssocType(iface.m_Types[j]);
        if (r.failed_) {
          return;
        }
      }
      const size_t cn = r.Count(kMaxVecItems, 4);
      if (r.failed_) {
        return;
      }
      iface.m_Constants.resize(cn);
      for (size_t j = 0; j < cn; ++j) {
        ReadAssocConst(iface.m_Constants[j]);
        if (r.failed_) {
          return;
        }
      }
      ReadTargetPreds(iface.m_TargetConditions);
      iface.m_Poisoned = r.ReadBool();
      iface.m_Placeholder = r.ReadBool();
      iface.m_UnsafeInterface = r.ReadBool();
      iface.m_Doc = r.ReadSpan();
      ReadBuiltinAnns(iface.m_Annotations);
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    m.m_Functions.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadFunction(m.m_Functions[i]);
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
    m.m_SynthesizedMethods.resize(n);
    for (size_t i = 0; i < n; ++i) {
      if (r.ReadBool()) {
        m.m_SynthesizedMethods[i] = std::make_unique<Function>();
        ReadFunction(*m.m_SynthesizedMethods[i]);
        if (r.failed_) {
          return;
        }
      }
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    m.m_Constants.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& c = m.m_Constants[i];
      c.m_Name = r.ReadString();
      c.m_LinkName = r.ReadString();
      ReadType(c.m_Type, false);
      c.m_Expr = ReadOptExpr();
      c.m_Span = r.ReadSpan();
      c.m_PublicSymbol = r.ReadBool();
      c.m_Symbol = static_cast<int>(r.ReadVarInt());
      ReadTargetPreds(c.m_TargetConditions);
      c.m_Poisoned = r.ReadBool();
      c.m_Placeholder = r.ReadBool();
      c.m_Late = r.ReadBool();
      c.m_Doc = r.ReadSpan();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    m.m_Aliases.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& al = m.m_Aliases[i];
      al.m_Name = r.ReadString();
      ReadType(al.m_Target, false);
      al.m_Span = r.ReadSpan();
      al.m_PublicSymbol = r.ReadBool();
      ReadTargetPreds(al.m_TargetConditions);
      ReadGenericParams(al.m_Generics);
      ReadOptType(al.m_Resolved);
      al.m_Active = r.ReadBool();
      al.m_Level = static_cast<size_t>(r.ReadVarUint());
      al.m_Depth = static_cast<size_t>(r.ReadVarUint());
      al.m_ResultPositions = static_cast<size_t>(r.ReadVarUint());
      al.m_Poisoned = r.ReadBool();
      al.m_Placeholder = r.ReadBool();
      al.m_Doc = r.ReadSpan();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    m.m_Globals.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& g = m.m_Globals[i];
      g.m_Name = r.ReadString();
      g.m_Span = r.ReadSpan();
      ReadOptType(g.m_Annotation);
      g.m_Initializer = ReadOptExpr();
      ReadType(g.m_Type, false);
      g.m_LinkName = r.ReadString();
      ReadTargetPreds(g.m_TargetConditions);
      ReadBuiltinAnns(g.m_Annotations);
      ReadUserAnns(g.m_UserAnnotations);
      g.m_MetaAnnotationTargets = r.ReadU8();
      g.m_Doc = r.ReadSpan();
      const uint16_t gflags = r.ReadU16();
      g.m_MutableBinding = (gflags & (1u << 0)) != 0;
      g.m_PublicSymbol = (gflags & (1u << 1)) != 0;
      g.m_CExtern = (gflags & (1u << 2)) != 0;
      g.m_Dllimport = (gflags & (1u << 3)) != 0;
      g.m_Poisoned = (gflags & (1u << 4)) != 0;
      g.m_IsStatic = (gflags & (1u << 5)) != 0;
      g.m_Writable = (gflags & (1u << 6)) != 0;
      g.m_PerThread = (gflags & (1u << 7)) != 0;
      g.m_Size = r.ReadVarUint();
      g.m_Align = r.ReadVarUint();
      g.m_Image = r.ReadRawString();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    m.m_StatementRecords.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& sr = m.m_StatementRecords[i];
      ReadType(sr.m_InterfaceType, false);
      ReadType(sr.m_Target, false);
      sr.m_Span = r.ReadSpan();
      sr.m_InterfaceSpan = r.ReadSpan();
      sr.m_TargetSpan = r.ReadSpan();
      const size_t tn = r.Count(kMaxVecItems, 4);
      if (r.failed_) {
        return;
      }
      sr.m_Types.resize(tn);
      for (size_t j = 0; j < tn; ++j) {
        ReadAssocType(sr.m_Types[j]);
      }
      ReadTargetPreds(sr.m_TargetConditions);
      ReadGenericParams(sr.m_StatementGenerics);
      ReadOptType(sr.m_ResolvedTarget);
      sr.m_Poisoned = r.ReadBool();
      sr.m_UnsafeMarker = r.ReadBool();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    m.m_Conformances.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& cd = m.m_Conformances[i];
      ReadType(cd.m_InterfaceType, false);
      ReadType(cd.m_Target, false);
      cd.m_Span = r.ReadSpan();
      cd.m_InterfaceSpan = r.ReadSpan();
      cd.m_TargetSpan = r.ReadSpan();
      cd.m_UnsafeMarker = r.ReadBool();
      cd.m_Negated = r.ReadBool();
      cd.m_StatementSpan = r.ReadSpan();
      cd.m_Statement = r.ReadBool();
      ReadTargetPreds(cd.m_TargetConditions);
      ReadGenericParams(cd.m_StatementGenerics);
      cd.m_Doc = r.ReadSpan();
      ReadOptType(cd.m_ResolvedTarget);
      if (r.ReadBool()) {
        cd.m_StatementRecord = static_cast<size_t>(r.ReadVarUint());
      }
      if (r.ReadBool()) {
        cd.m_Owner = static_cast<size_t>(r.ReadVarUint());
      }
      cd.m_OwnerEnumeration = r.ReadBool();
      cd.m_Poisoned = r.ReadBool();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    m.m_AssociatedDefinitions.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& ad = m.m_AssociatedDefinitions[i];
      ReadType(ad.m_Owner, false);
      ReadOptType(ad.m_Interface);
      ad.m_Name = r.ReadString();
      ReadType(ad.m_Type, false);
      ad.m_Span = r.ReadSpan();
      ReadTargetPreds(ad.m_TargetConditions);
      ReadOptType(ad.m_Resolved);
      ad.m_Statement = r.ReadBool();
      ad.m_Poisoned = r.ReadBool();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 4);
    if (r.failed_) {
      return;
    }
    m.m_ExplicitOwnerArgs.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& eo = m.m_ExplicitOwnerArgs[i];
      eo.m_Owner = r.ReadString();
      eo.m_Suggestion = r.ReadString();
      eo.m_Span = r.ReadSpan();
      const size_t rn = r.Count(kMaxVecItems, 1);
      if (r.failed_) {
        return;
      }
      eo.m_Respell.resize(rn);
      for (size_t j = 0; j < rn; ++j) {
        eo.m_Respell[j] = r.ReadString();
      }
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    m.m_StaticAsserts.resize(n);
    for (size_t i = 0; i < n; ++i) {
      m.m_StaticAsserts[i].m_Expr = ReadOptExpr();
      m.m_StaticAsserts[i].m_Span = r.ReadSpan();
      ReadTargetPreds(m.m_StaticAsserts[i].m_TargetConditions);
    }
  }
}

}  // namespace Agni::snapshot_internal
