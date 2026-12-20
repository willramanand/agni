#include "cache/snapshot/model_writer.h"

#include <cstdint>
#include <string>

#include "cache/snapshot/binary.h"
#include "cache/snapshot/pointer_lookup.h"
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
      w.WriteString(st->type.name.str());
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
  const auto& m = u.module;
  if (!m.embeds.empty() || (!allow_bypassed_hops && !u.embedded.empty()) ||
      !m.condition_blocks.empty()) {
    ok = false;
    return;
  }
  w.WriteString(m.name);
  w.WriteSpan(m.doc);
  w.WriteBool(m.inactive);
  WriteTargetPreds(m.target_conditions);
  w.WriteVarUint(m.condition_inputs.size());
  for (const auto& ci : m.condition_inputs) {
    w.WriteString(ci);
  }
  w.WriteVarUint(u.inactive_spans.size());
  for (const auto& sp : u.inactive_spans) {
    w.WriteSpan(sp);
  }
  w.WriteVarUint(u.implicit_import_uses.size());
  for (const Module* im : u.implicit_import_uses) {
    WriteModRef(im);
  }

  // Imports
  w.WriteVarUint(m.imports.size());
  for (const auto& imp : m.imports) {
    w.WriteString(imp.path);
    w.WriteString(imp.alias);
    w.WriteSpan(imp.span);
    WriteTargetPreds(imp.target_conditions);
    w.WriteBool(imp.public_symbol);
  }

  // Visibility sets
  w.WriteVarUint(m.std_only.size());
  for (const auto& [k, sp] : m.std_only) {
    w.WriteString(k);
    w.WriteSpan(sp);
  }
  w.WriteVarUint(m.pkg_only.size());
  for (const auto& [k, sp] : m.pkg_only) {
    w.WriteString(k);
    w.WriteSpan(sp);
  }

  // Structures, Enumerations, Interfaces, Functions, Synthesized Methods
  w.WriteVarUint(m.structures.size());
  for (const auto& s : m.structures) {
    WriteStructure(s, false);
  }

  w.WriteVarUint(m.enumerations.size());
  for (const auto& e : m.enumerations) {
    WriteEnumeration(e, false);
  }

  w.WriteVarUint(m.interfaces.size());
  for (const auto& iface : m.interfaces) {
    w.WriteString(iface.name);
    w.WriteString(iface.module_name);
    w.WriteSpan(iface.span);
    w.WriteBool(iface.public_symbol);
    WriteGenericParams(iface.generics);
    w.WriteVarUint(iface.requirements.size());
    for (const auto& req : iface.requirements) {
      WriteFunction(req);
    }
    w.WriteVarUint(iface.types.size());
    for (const auto& at : iface.types) {
      WriteAssocType(at);
    }
    w.WriteVarUint(iface.constants.size());
    for (const auto& ac : iface.constants) {
      WriteAssocConst(ac);
    }
    WriteTargetPreds(iface.target_conditions);
    w.WriteBool(iface.poisoned);
    w.WriteBool(iface.placeholder);
    w.WriteBool(iface.unsafe_interface);
    w.WriteSpan(iface.doc);
    WriteBuiltinAnns(iface.annotations);
  }

  w.WriteVarUint(m.functions.size());
  for (const auto& f : m.functions) {
    WriteFunction(f);
  }

  w.WriteVarUint(m.synthesized_methods.size());
  for (const auto& fp : m.synthesized_methods) {
    w.WriteBool(fp != nullptr);
    if (fp) {
      WriteFunction(*fp);
    }
  }

  // Constants
  w.WriteVarUint(m.constants.size());
  for (const auto& c : m.constants) {
    w.WriteString(c.name);
    w.WriteString(c.link_name);
    WriteType(c.type);
    WriteOptExpr(c.expr.get());
    w.WriteSpan(c.span);
    w.WriteBool(c.public_symbol);
    w.WriteVarInt(c.symbol);
    WriteTargetPreds(c.target_conditions);
    w.WriteBool(c.poisoned);
    w.WriteBool(c.placeholder);
    w.WriteBool(c.late);
    w.WriteSpan(c.doc);
  }

  // Aliases
  w.WriteVarUint(m.aliases.size());
  for (const auto& al : m.aliases) {
    w.WriteString(al.name);
    WriteType(al.target);
    w.WriteSpan(al.span);
    w.WriteBool(al.public_symbol);
    WriteTargetPreds(al.target_conditions);
    WriteGenericParams(al.generics);
    WriteOptType(al.resolved);
    w.WriteBool(al.active);
    w.WriteVarUint(al.level);
    w.WriteVarUint(al.depth);
    w.WriteVarUint(al.result_positions);
    w.WriteBool(al.poisoned);
    w.WriteBool(al.placeholder);
    w.WriteSpan(al.doc);
  }

  // Globals
  w.WriteVarUint(m.globals.size());
  for (const auto& g : m.globals) {
    w.WriteString(g.name);
    w.WriteSpan(g.span);
    WriteOptType(g.annotation);
    WriteOptExpr(g.initializer.get());
    WriteType(g.type);
    w.WriteString(g.link_name);
    WriteTargetPreds(g.target_conditions);
    WriteBuiltinAnns(g.annotations);
    WriteUserAnns(g.user_annotations);
    w.WriteU8(g.meta_annotation_targets);
    w.WriteSpan(g.doc);
    uint16_t gflags = 0;
    if (g.mutable_binding) {
      gflags |= (1u << 0);
    }
    if (g.public_symbol) {
      gflags |= (1u << 1);
    }
    if (g.c_extern) {
      gflags |= (1u << 2);
    }
    if (g.dllimport) {
      gflags |= (1u << 3);
    }
    if (g.poisoned) {
      gflags |= (1u << 4);
    }
    if (g.is_static) {
      gflags |= (1u << 5);
    }
    if (g.writable) {
      gflags |= (1u << 6);
    }
    if (g.per_thread) {
      gflags |= (1u << 7);
    }
    w.WriteU16(gflags);
    w.WriteVarUint(g.size);
    w.WriteVarUint(g.align);
    w.WriteRawString(g.image);
  }

  // Statement records
  w.WriteVarUint(m.statement_records.size());
  for (const auto& sr : m.statement_records) {
    WriteType(sr.interface_type);
    WriteType(sr.target);
    w.WriteSpan(sr.span);
    w.WriteSpan(sr.interface_span);
    w.WriteSpan(sr.target_span);
    w.WriteVarUint(sr.types.size());
    for (const auto& at : sr.types) {
      WriteAssocType(at);
    }
    WriteTargetPreds(sr.target_conditions);
    WriteGenericParams(sr.statement_generics);
    WriteOptType(sr.resolved_target);
    w.WriteBool(sr.poisoned);
    w.WriteBool(sr.unsafe_marker);
  }

  // Conformances
  w.WriteVarUint(m.conformances.size());
  for (const auto& cd : m.conformances) {
    WriteType(cd.interface_type);
    WriteType(cd.target);
    w.WriteSpan(cd.span);
    w.WriteSpan(cd.interface_span);
    w.WriteSpan(cd.target_span);
    w.WriteBool(cd.unsafe_marker);
    w.WriteBool(cd.negated);
    w.WriteSpan(cd.statement_span);
    w.WriteBool(cd.statement);
    WriteTargetPreds(cd.target_conditions);
    WriteGenericParams(cd.statement_generics);
    w.WriteSpan(cd.doc);
    WriteOptType(cd.resolved_target);
    w.WriteBool(cd.statement_record.has_value());
    if (cd.statement_record) {
      w.WriteVarUint(*cd.statement_record);
    }
    w.WriteBool(cd.owner.has_value());
    if (cd.owner) {
      w.WriteVarUint(*cd.owner);
    }
    w.WriteBool(cd.owner_enumeration);
    w.WriteBool(cd.poisoned);
  }

  // Associated definitions
  w.WriteVarUint(m.associated_definitions.size());
  for (const auto& ad : m.associated_definitions) {
    WriteType(ad.owner);
    WriteOptType(ad.interface);
    w.WriteString(ad.name);
    WriteType(ad.type);
    w.WriteSpan(ad.span);
    WriteTargetPreds(ad.target_conditions);
    WriteOptType(ad.resolved);
    w.WriteBool(ad.statement);
    w.WriteBool(ad.poisoned);
  }

  // ExplicitOwnerArgs
  w.WriteVarUint(m.explicit_owner_args.size());
  for (const auto& eo : m.explicit_owner_args) {
    w.WriteString(eo.owner);
    w.WriteString(eo.suggestion);
    w.WriteSpan(eo.span);
    w.WriteVarUint(eo.respell.size());
    for (const auto& rs : eo.respell) {
      w.WriteString(rs);
    }
  }

  // Static assertions
  w.WriteVarUint(m.static_asserts.size());
  for (const auto& sa : m.static_asserts) {
    WriteOptExpr(sa.expr.get());
    w.WriteSpan(sa.span);
    WriteTargetPreds(sa.target_conditions);
  }
}

}  // namespace Agni::snapshot_internal
