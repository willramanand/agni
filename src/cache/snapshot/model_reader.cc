#include "cache/snapshot/model_reader.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "base/StringHash.hpp"
#include "cache/snapshot/ModelReaderInternal.hpp"
#include "cache/snapshot/binary.h"
#include "cache/snapshot/format.h"
#include "cache/snapshot/references.h"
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
    return ref.fn_idx < u.module.functions.size()
               ? &u.module.functions[ref.fn_idx]
               : nullptr;
  }
  if (ref.kind == 2) {
    return ref.fn_idx < u.module.synthesized_methods.size()
               ? u.module.synthesized_methods[ref.fn_idx].get()
               : nullptr;
  }
  if (ref.kind == 3) {
    return ref.fn_idx < u.module.functions.size()
               ? u.module.functions[ref.fn_idx].async_poll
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
  return live_program->units[it->second].get();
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
  Unit* u = live_program->units[it->second].get();
  if (ref.iface_idx >= u->module.interfaces.size()) {
    return {nullptr, nullptr};
  }
  return {u, &u->module.interfaces[ref.iface_idx]};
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
  Unit* u = live_program->units[it->second].get();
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
    const auto found = live_program->structures->find(ref.env_name);
    if (found == live_program->structures->end()) {
      return nullptr;
    }
    const Structure* env = found->second;
    return env && (env->closure || env->async_fn) && !env->instance_of &&
                   env->module_name == ref.module_name
               ? env
               : nullptr;
  }
  const Unit& u = *live_program->units[it->second];
  return ref.struct_idx < u.module.structures.size()
             ? &u.module.structures[ref.struct_idx]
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
  const Unit& u = *live_program->units[it->second];
  return ref.enum_idx < u.module.enumerations.size()
             ? &u.module.enumerations[ref.enum_idx]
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
  const Unit& u = *live_program->units[it->second];
  return ref.const_idx < u.module.constants.size()
             ? &u.module.constants[ref.const_idx]
             : nullptr;
}

void AstReader::ReadTargetPred(TargetPredicate& p) {
  const DepthGuard dg(r);
  if (!dg.ok) {
    return;
  }
  const uint8_t k = r.ReadU8();
  if (k > static_cast<uint8_t>(TargetPredicate::Not)) {
    r.Fail();
    return;
  }
  p.kind = static_cast<TargetPredicate::Kind>(k);
  p.predicate = r.ReadString();
  p.value = r.ReadString();
  p.span = r.ReadSpan();
  const size_t n = r.Count(kMaxVecItems, 4);
  if (r.failed_) {
    return;
  }
  p.children.resize(n);
  for (size_t i = 0; i < n; ++i) {
    ReadTargetPred(p.children[i]);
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
  a.space = r.ReadString();
  a.name = r.ReadString();
  if (r.ReadBool()) {
    a.number = static_cast<unsigned long long>(r.ReadVarUint());
  }
  if (r.ReadBool()) {
    a.text = r.ReadString();
  }
  a.span = r.ReadSpan();
  const size_t n = r.Count(kMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  a.more_texts.resize(n);
  for (size_t i = 0; i < n; ++i) {
    a.more_texts[i] = r.ReadString();
  }
  if (r.ReadBool()) {
    a.constant = r.ReadString();
  }
  a.constant_span = r.ReadSpan();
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
  u.path = r.ReadString();
  const size_t n = r.Count(kMaxVecItems, 2);
  if (r.failed_) {
    return;
  }
  u.segment_spans.resize(n);
  for (size_t i = 0; i < n; ++i) {
    u.segment_spans[i] = r.ReadSpan();
  }
  u.path_span = r.ReadSpan();
  u.span = r.ReadSpan();
  if (auto e = [&] {
        AstArenaPauseGuard pause;
        return ReadOptExpr();
      }()) {
    u.init = to_shared_expr(std::move(e));
  }
  u.resolved_struct = r.ReadString();
  u.canonical_value = r.ReadString();
  u.display_value = r.ReadString();
  if (auto e = [&] {
        AstArenaPauseGuard pause;
        return ReadOptExpr();
      }()) {
    u.evaluated = to_shared_expr(std::move(e));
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
  m.name = r.ReadString();
  m.doc = r.ReadSpan();
  m.inactive = r.ReadBool();
  ReadTargetPreds(m.target_conditions);
  {
    const size_t n = r.Count(kMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    m.condition_inputs.resize(n);
    for (size_t i = 0; i < n; ++i) {
      m.condition_inputs[i] = r.ReadString();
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
    m.imports.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& imp = m.imports[i];
      imp.path = r.ReadString();
      imp.alias = r.ReadString();
      imp.span = r.ReadSpan();
      ReadTargetPreds(imp.target_conditions);
      imp.public_symbol = r.ReadBool();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    m.std_only.resize(n);
    for (size_t i = 0; i < n; ++i) {
      m.std_only[i].first = r.ReadString();
      m.std_only[i].second = r.ReadSpan();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    m.pkg_only.resize(n);
    for (size_t i = 0; i < n; ++i) {
      m.pkg_only[i].first = r.ReadString();
      m.pkg_only[i].second = r.ReadSpan();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    m.structures.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadStructure(m.structures[i], false, i);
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
    m.enumerations.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadEnumeration(m.enumerations[i], false, i);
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
    m.interfaces.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& iface = m.interfaces[i];
      iface.name = r.ReadString();
      iface.module_name = r.ReadString();
      iface.span = r.ReadSpan();
      iface.public_symbol = r.ReadBool();
      ReadGenericParams(iface.generics);
      const size_t rn = r.Count(kMaxVecItems, 8);
      if (r.failed_) {
        return;
      }
      iface.requirements.resize(rn);
      for (size_t j = 0; j < rn; ++j) {
        ReadFunction(iface.requirements[j]);
        if (r.failed_) {
          return;
        }
      }
      const size_t tn = r.Count(kMaxVecItems, 4);
      if (r.failed_) {
        return;
      }
      iface.types.resize(tn);
      for (size_t j = 0; j < tn; ++j) {
        ReadAssocType(iface.types[j]);
        if (r.failed_) {
          return;
        }
      }
      const size_t cn = r.Count(kMaxVecItems, 4);
      if (r.failed_) {
        return;
      }
      iface.constants.resize(cn);
      for (size_t j = 0; j < cn; ++j) {
        ReadAssocConst(iface.constants[j]);
        if (r.failed_) {
          return;
        }
      }
      ReadTargetPreds(iface.target_conditions);
      iface.poisoned = r.ReadBool();
      iface.placeholder = r.ReadBool();
      iface.unsafe_interface = r.ReadBool();
      iface.doc = r.ReadSpan();
      ReadBuiltinAnns(iface.annotations);
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    m.functions.resize(n);
    for (size_t i = 0; i < n; ++i) {
      ReadFunction(m.functions[i]);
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
    m.synthesized_methods.resize(n);
    for (size_t i = 0; i < n; ++i) {
      if (r.ReadBool()) {
        m.synthesized_methods[i] = std::make_unique<Function>();
        ReadFunction(*m.synthesized_methods[i]);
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
    m.constants.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& c = m.constants[i];
      c.name = r.ReadString();
      c.link_name = r.ReadString();
      ReadType(c.type, false);
      c.expr = ReadOptExpr();
      c.span = r.ReadSpan();
      c.public_symbol = r.ReadBool();
      c.symbol = static_cast<int>(r.ReadVarInt());
      ReadTargetPreds(c.target_conditions);
      c.poisoned = r.ReadBool();
      c.placeholder = r.ReadBool();
      c.late = r.ReadBool();
      c.doc = r.ReadSpan();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    m.aliases.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& al = m.aliases[i];
      al.name = r.ReadString();
      ReadType(al.target, false);
      al.span = r.ReadSpan();
      al.public_symbol = r.ReadBool();
      ReadTargetPreds(al.target_conditions);
      ReadGenericParams(al.generics);
      ReadOptType(al.resolved);
      al.active = r.ReadBool();
      al.level = static_cast<size_t>(r.ReadVarUint());
      al.depth = static_cast<size_t>(r.ReadVarUint());
      al.result_positions = static_cast<size_t>(r.ReadVarUint());
      al.poisoned = r.ReadBool();
      al.placeholder = r.ReadBool();
      al.doc = r.ReadSpan();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    m.globals.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& g = m.globals[i];
      g.name = r.ReadString();
      g.span = r.ReadSpan();
      ReadOptType(g.annotation);
      g.initializer = ReadOptExpr();
      ReadType(g.type, false);
      g.link_name = r.ReadString();
      ReadTargetPreds(g.target_conditions);
      ReadBuiltinAnns(g.annotations);
      ReadUserAnns(g.user_annotations);
      g.meta_annotation_targets = r.ReadU8();
      g.doc = r.ReadSpan();
      const uint16_t gflags = r.ReadU16();
      g.mutable_binding = (gflags & (1u << 0)) != 0;
      g.public_symbol = (gflags & (1u << 1)) != 0;
      g.c_extern = (gflags & (1u << 2)) != 0;
      g.dllimport = (gflags & (1u << 3)) != 0;
      g.poisoned = (gflags & (1u << 4)) != 0;
      g.is_static = (gflags & (1u << 5)) != 0;
      g.writable = (gflags & (1u << 6)) != 0;
      g.per_thread = (gflags & (1u << 7)) != 0;
      g.size = r.ReadVarUint();
      g.align = r.ReadVarUint();
      g.image = r.ReadRawString();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    m.statement_records.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& sr = m.statement_records[i];
      ReadType(sr.interface_type, false);
      ReadType(sr.target, false);
      sr.span = r.ReadSpan();
      sr.interface_span = r.ReadSpan();
      sr.target_span = r.ReadSpan();
      const size_t tn = r.Count(kMaxVecItems, 4);
      if (r.failed_) {
        return;
      }
      sr.types.resize(tn);
      for (size_t j = 0; j < tn; ++j) {
        ReadAssocType(sr.types[j]);
      }
      ReadTargetPreds(sr.target_conditions);
      ReadGenericParams(sr.statement_generics);
      ReadOptType(sr.resolved_target);
      sr.poisoned = r.ReadBool();
      sr.unsafe_marker = r.ReadBool();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    m.conformances.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& cd = m.conformances[i];
      ReadType(cd.interface_type, false);
      ReadType(cd.target, false);
      cd.span = r.ReadSpan();
      cd.interface_span = r.ReadSpan();
      cd.target_span = r.ReadSpan();
      cd.unsafe_marker = r.ReadBool();
      cd.negated = r.ReadBool();
      cd.statement_span = r.ReadSpan();
      cd.statement = r.ReadBool();
      ReadTargetPreds(cd.target_conditions);
      ReadGenericParams(cd.statement_generics);
      cd.doc = r.ReadSpan();
      ReadOptType(cd.resolved_target);
      if (r.ReadBool()) {
        cd.statement_record = static_cast<size_t>(r.ReadVarUint());
      }
      if (r.ReadBool()) {
        cd.owner = static_cast<size_t>(r.ReadVarUint());
      }
      cd.owner_enumeration = r.ReadBool();
      cd.poisoned = r.ReadBool();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    m.associated_definitions.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& ad = m.associated_definitions[i];
      ReadType(ad.owner, false);
      ReadOptType(ad.interface);
      ad.name = r.ReadString();
      ReadType(ad.type, false);
      ad.span = r.ReadSpan();
      ReadTargetPreds(ad.target_conditions);
      ReadOptType(ad.resolved);
      ad.statement = r.ReadBool();
      ad.poisoned = r.ReadBool();
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 4);
    if (r.failed_) {
      return;
    }
    m.explicit_owner_args.resize(n);
    for (size_t i = 0; i < n; ++i) {
      auto& eo = m.explicit_owner_args[i];
      eo.owner = r.ReadString();
      eo.suggestion = r.ReadString();
      eo.span = r.ReadSpan();
      const size_t rn = r.Count(kMaxVecItems, 1);
      if (r.failed_) {
        return;
      }
      eo.respell.resize(rn);
      for (size_t j = 0; j < rn; ++j) {
        eo.respell[j] = r.ReadString();
      }
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    m.static_asserts.resize(n);
    for (size_t i = 0; i < n; ++i) {
      m.static_asserts[i].expr = ReadOptExpr();
      m.static_asserts[i].span = r.ReadSpan();
      ReadTargetPreds(m.static_asserts[i].target_conditions);
    }
  }
}

}  // namespace Agni::snapshot_internal
