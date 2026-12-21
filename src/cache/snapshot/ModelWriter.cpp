#include "cache/snapshot/ModelWriter.hpp"

#include <cstdint>
#include <string>

#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/PointerLookup.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Unit.hpp"

namespace Agni::snapshot_internal {

void AstWriter::Touch(const std::string& mod) {
  if (touched_modules && !mod.empty()) {
    touched_modules->insert(mod);
  }
}

void AstWriter::WriteUnitRef(const Unit* u) {
  if (!u) {
    w.WriteString("");
    return;
  }
  const auto it = ptrs.unit_to_mod.find(u);
  if (it == ptrs.unit_to_mod.end()) {
    ok = false;
    w.WriteString("");
    return;
  }
  Touch(it->second);
  w.WriteString(it->second);
}

void AstWriter::WriteModRef(const Module* m) {
  if (!m) {
    w.WriteString("");
    return;
  }
  const auto it = ptrs.mod_to_name.find(m);
  if (it == ptrs.mod_to_name.end()) {
    ok = false;
    w.WriteString("");
    return;
  }
  Touch(it->second);
  w.WriteString(it->second);
}

void AstWriter::WriteIfaceRef(const Interface* iface) {
  if (!iface) {
    w.WriteU8(0);
    return;
  }
  const auto it = ptrs.iface_to_ref.find(iface);
  if (it == ptrs.iface_to_ref.end()) {
    ok = false;
    w.WriteU8(0);
    return;
  }
  Touch(it->second.module_name);
  w.WriteU8(1);
  w.WriteString(it->second.module_name);
  w.WriteVarUint(it->second.iface_idx);
}

void AstWriter::WriteFnRef(const Function* fn) {
  if (!fn) {
    w.WriteU8(0);
    return;
  }
  const auto it = ptrs.fn_to_ref.find(fn);
  if (it == ptrs.fn_to_ref.end()) {
    ok = false;
    w.WriteU8(0);
    return;
  }
  Touch(it->second.module_name);
  w.WriteU8(it->second.kind);
  w.WriteString(it->second.module_name);
  w.WriteVarUint(it->second.fn_idx);
}

void AstWriter::WriteStructRef(const Structure* st) {
  if (!st) {
    w.WriteU8(0);
    return;
  }
  const auto it = ptrs.struct_to_ref.find(st);
  if (it == ptrs.struct_to_ref.end()) {
    if (const auto env = ptrs.closure_env_to_mod.find(st);
        env != ptrs.closure_env_to_mod.end()) {
      Touch(env->second);
      w.WriteU8(2);
      w.WriteString(env->second);
      w.WriteString(st->m_Type.m_Name.Str());
      return;
    }
    ok = false;
    w.WriteU8(0);
    return;
  }
  Touch(it->second.module_name);
  w.WriteU8(1);
  w.WriteString(it->second.module_name);
  w.WriteVarUint(it->second.struct_idx);
}

void AstWriter::WriteEnumRef(const Enumeration* en) {
  if (!en) {
    w.WriteU8(0);
    return;
  }
  const auto it = ptrs.enum_to_ref.find(en);
  if (it == ptrs.enum_to_ref.end()) {
    ok = false;
    w.WriteU8(0);
    return;
  }
  Touch(it->second.module_name);
  w.WriteU8(1);
  w.WriteString(it->second.module_name);
  w.WriteVarUint(it->second.enum_idx);
}

void AstWriter::WriteConstRef(const Constant* c) {
  if (!c) {
    w.WriteU8(0);
    return;
  }
  const auto it = ptrs.const_to_ref.find(c);
  if (it == ptrs.const_to_ref.end()) {
    ok = false;
    w.WriteU8(0);
    return;
  }
  Touch(it->second.module_name);
  w.WriteU8(1);
  w.WriteString(it->second.module_name);
  w.WriteVarUint(it->second.const_idx);
}

void AstWriter::WriteUnitBlob(const Unit& u, bool allow_bypassed_hops) {
  const auto& m = u.m_Module;
  if (!m.m_Embeds.empty() || (!allow_bypassed_hops && !u.m_Embedded.empty()) ||
      !m.m_ConditionBlocks.empty()) {
    ok = false;
    return;
  }
  w.WriteString(m.m_Name);
  w.WriteSpan(m.m_Doc);
  w.WriteBool(m.m_Inactive);
  WriteTargetPreds(m.m_TargetConditions);
  w.WriteVarUint(m.m_ConditionInputs.size());
  for (const auto& ci : m.m_ConditionInputs) {
    w.WriteString(ci);
  }
  w.WriteVarUint(u.m_InactiveSpans.size());
  for (const auto& sp : u.m_InactiveSpans) {
    w.WriteSpan(sp);
  }
  w.WriteVarUint(u.m_ImplicitImportUses.size());
  for (const Module* im : u.m_ImplicitImportUses) {
    WriteModRef(im);
  }

  // Imports
  w.WriteVarUint(m.m_Imports.size());
  for (const auto& imp : m.m_Imports) {
    w.WriteString(imp.m_Path);
    w.WriteString(imp.m_Alias);
    w.WriteSpan(imp.m_Span);
    WriteTargetPreds(imp.m_TargetConditions);
    w.WriteBool(imp.m_PublicSymbol);
  }

  // Visibility sets
  w.WriteVarUint(m.m_StdOnly.size());
  for (const auto& [k, sp] : m.m_StdOnly) {
    w.WriteString(k);
    w.WriteSpan(sp);
  }
  w.WriteVarUint(m.m_PkgOnly.size());
  for (const auto& [k, sp] : m.m_PkgOnly) {
    w.WriteString(k);
    w.WriteSpan(sp);
  }

  // Structures, Enumerations, Interfaces, Functions, Synthesized Methods
  w.WriteVarUint(m.m_Structures.size());
  for (const auto& s : m.m_Structures) {
    WriteStructure(s, false);
  }

  w.WriteVarUint(m.m_Enumerations.size());
  for (const auto& e : m.m_Enumerations) {
    WriteEnumeration(e, false);
  }

  w.WriteVarUint(m.m_Interfaces.size());
  for (const auto& iface : m.m_Interfaces) {
    w.WriteString(iface.m_Name);
    w.WriteString(iface.m_ModuleName);
    w.WriteSpan(iface.m_Span);
    w.WriteBool(iface.m_PublicSymbol);
    WriteGenericParams(iface.m_Generics);
    w.WriteVarUint(iface.m_Requirements.size());
    for (const auto& req : iface.m_Requirements) {
      WriteFunction(req);
    }
    w.WriteVarUint(iface.m_Types.size());
    for (const auto& at : iface.m_Types) {
      WriteAssocType(at);
    }
    w.WriteVarUint(iface.m_Constants.size());
    for (const auto& ac : iface.m_Constants) {
      WriteAssocConst(ac);
    }
    WriteTargetPreds(iface.m_TargetConditions);
    w.WriteBool(iface.m_Poisoned);
    w.WriteBool(iface.m_Placeholder);
    w.WriteBool(iface.m_UnsafeInterface);
    w.WriteSpan(iface.m_Doc);
    WriteBuiltinAnns(iface.m_Annotations);
  }

  w.WriteVarUint(m.m_Functions.size());
  for (const auto& f : m.m_Functions) {
    WriteFunction(f);
  }

  w.WriteVarUint(m.m_SynthesizedMethods.size());
  for (const auto& fp : m.m_SynthesizedMethods) {
    w.WriteBool(fp != nullptr);
    if (fp) {
      WriteFunction(*fp);
    }
  }

  // Constants
  w.WriteVarUint(m.m_Constants.size());
  for (const auto& c : m.m_Constants) {
    w.WriteString(c.m_Name);
    w.WriteString(c.m_LinkName);
    WriteType(c.m_Type);
    WriteOptExpr(c.m_Expr.Get());
    w.WriteSpan(c.m_Span);
    w.WriteBool(c.m_PublicSymbol);
    w.WriteVarInt(c.m_Symbol);
    WriteTargetPreds(c.m_TargetConditions);
    w.WriteBool(c.m_Poisoned);
    w.WriteBool(c.m_Placeholder);
    w.WriteBool(c.m_Late);
    w.WriteSpan(c.m_Doc);
  }

  // Aliases
  w.WriteVarUint(m.m_Aliases.size());
  for (const auto& al : m.m_Aliases) {
    w.WriteString(al.m_Name);
    WriteType(al.m_Target);
    w.WriteSpan(al.m_Span);
    w.WriteBool(al.m_PublicSymbol);
    WriteTargetPreds(al.m_TargetConditions);
    WriteGenericParams(al.m_Generics);
    WriteOptType(al.m_Resolved);
    w.WriteBool(al.m_Active);
    w.WriteVarUint(al.m_Level);
    w.WriteVarUint(al.m_Depth);
    w.WriteVarUint(al.m_ResultPositions);
    w.WriteBool(al.m_Poisoned);
    w.WriteBool(al.m_Placeholder);
    w.WriteSpan(al.m_Doc);
  }

  // Globals
  w.WriteVarUint(m.m_Globals.size());
  for (const auto& g : m.m_Globals) {
    w.WriteString(g.m_Name);
    w.WriteSpan(g.m_Span);
    WriteOptType(g.m_Annotation);
    WriteOptExpr(g.m_Initializer.Get());
    WriteType(g.m_Type);
    w.WriteString(g.m_LinkName);
    WriteTargetPreds(g.m_TargetConditions);
    WriteBuiltinAnns(g.m_Annotations);
    WriteUserAnns(g.m_UserAnnotations);
    w.WriteU8(g.m_MetaAnnotationTargets);
    w.WriteSpan(g.m_Doc);
    uint16_t gflags = 0;
    if (g.m_MutableBinding) {
      gflags |= (1u << 0);
    }
    if (g.m_PublicSymbol) {
      gflags |= (1u << 1);
    }
    if (g.m_CExtern) {
      gflags |= (1u << 2);
    }
    if (g.m_Dllimport) {
      gflags |= (1u << 3);
    }
    if (g.m_Poisoned) {
      gflags |= (1u << 4);
    }
    if (g.m_IsStatic) {
      gflags |= (1u << 5);
    }
    if (g.m_Writable) {
      gflags |= (1u << 6);
    }
    if (g.m_PerThread) {
      gflags |= (1u << 7);
    }
    w.WriteU16(gflags);
    w.WriteVarUint(g.m_Size);
    w.WriteVarUint(g.m_Align);
    w.WriteRawString(g.m_Image);
  }

  // Statement records
  w.WriteVarUint(m.m_StatementRecords.size());
  for (const auto& sr : m.m_StatementRecords) {
    WriteType(sr.m_InterfaceType);
    WriteType(sr.m_Target);
    w.WriteSpan(sr.m_Span);
    w.WriteSpan(sr.m_InterfaceSpan);
    w.WriteSpan(sr.m_TargetSpan);
    w.WriteVarUint(sr.m_Types.size());
    for (const auto& at : sr.m_Types) {
      WriteAssocType(at);
    }
    WriteTargetPreds(sr.m_TargetConditions);
    WriteGenericParams(sr.m_StatementGenerics);
    WriteOptType(sr.m_ResolvedTarget);
    w.WriteBool(sr.m_Poisoned);
    w.WriteBool(sr.m_UnsafeMarker);
  }

  // Conformances
  w.WriteVarUint(m.m_Conformances.size());
  for (const auto& cd : m.m_Conformances) {
    WriteType(cd.m_InterfaceType);
    WriteType(cd.m_Target);
    w.WriteSpan(cd.m_Span);
    w.WriteSpan(cd.m_InterfaceSpan);
    w.WriteSpan(cd.m_TargetSpan);
    w.WriteBool(cd.m_UnsafeMarker);
    w.WriteBool(cd.m_Negated);
    w.WriteSpan(cd.m_StatementSpan);
    w.WriteBool(cd.m_Statement);
    WriteTargetPreds(cd.m_TargetConditions);
    WriteGenericParams(cd.m_StatementGenerics);
    w.WriteSpan(cd.m_Doc);
    WriteOptType(cd.m_ResolvedTarget);
    w.WriteBool(cd.m_StatementRecord.has_value());
    if (cd.m_StatementRecord) {
      w.WriteVarUint(*cd.m_StatementRecord);
    }
    w.WriteBool(cd.m_Owner.has_value());
    if (cd.m_Owner) {
      w.WriteVarUint(*cd.m_Owner);
    }
    w.WriteBool(cd.m_OwnerEnumeration);
    w.WriteBool(cd.m_Poisoned);
  }

  // Associated definitions
  w.WriteVarUint(m.m_AssociatedDefinitions.size());
  for (const auto& ad : m.m_AssociatedDefinitions) {
    WriteType(ad.m_Owner);
    WriteOptType(ad.m_Interface);
    w.WriteString(ad.m_Name);
    WriteType(ad.m_Type);
    w.WriteSpan(ad.m_Span);
    WriteTargetPreds(ad.m_TargetConditions);
    WriteOptType(ad.m_Resolved);
    w.WriteBool(ad.m_Statement);
    w.WriteBool(ad.m_Poisoned);
  }

  // ExplicitOwnerArgs
  w.WriteVarUint(m.m_ExplicitOwnerArgs.size());
  for (const auto& eo : m.m_ExplicitOwnerArgs) {
    w.WriteString(eo.m_Owner);
    w.WriteString(eo.m_Suggestion);
    w.WriteSpan(eo.m_Span);
    w.WriteVarUint(eo.m_Respell.size());
    for (const auto& rs : eo.m_Respell) {
      w.WriteString(rs);
    }
  }

  // Static assertions
  w.WriteVarUint(m.m_StaticAsserts.size());
  for (const auto& sa : m.m_StaticAsserts) {
    WriteOptExpr(sa.m_Expr.Get());
    w.WriteSpan(sa.m_Span);
    WriteTargetPreds(sa.m_TargetConditions);
  }
}

}  // namespace Agni::snapshot_internal
