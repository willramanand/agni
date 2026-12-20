#include "cache/snapshot/SyntaxWriterInternal.hpp"

#include <cstdint>
#include <string>

#include "model/Declarations.hpp"
#include "model/Module.hpp"

namespace Agni::syntax_codec_internal {

void AstEncoder::WriteField(const Field& f) {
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

void AstEncoder::WriteAssocType(const AssociatedType& at) {
  w.WriteString(at.name);
  WriteOptType(at.type);
  w.WriteSpan(at.span);
  WriteOptType(at.resolved);
  w.WriteBool(at.ref);
  w.WriteSpan(at.doc);
  w.WriteBool(at.head != std::string::npos);
  if (at.head != std::string::npos) {
    w.WriteVarUint(at.head);
  }
  WriteGenericParams(at.bound);
  w.WriteBool(at.bound_resolved);
}

void AstEncoder::WriteModule(const Module& m) {
  w.WriteString(m.name);
  w.WriteSpan(m.declared_std_root);
  w.WriteSpan(m.doc);
  w.WriteBool(m.inactive);

  w.VecSize(m.functions.size());
  for (const auto& f : m.functions) {
    WriteFunction(f);
  }
  w.VecSize(m.constants.size());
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
  w.VecSize(m.aliases.size());
  for (const auto& a : m.aliases) {
    w.WriteString(a.name);
    WriteType(a.target);
    w.WriteSpan(a.span);
    w.WriteBool(a.public_symbol);
    WriteTargetPreds(a.target_conditions);
    WriteGenericParams(a.generics);
    WriteOptType(a.resolved);
    w.WriteBool(a.active);
    w.WriteVarUint(a.level);
    w.WriteVarUint(a.depth);
    w.WriteVarUint(a.result_positions);
    w.WriteBool(a.poisoned);
    w.WriteBool(a.placeholder);
    w.WriteSpan(a.doc);
  }
  w.VecSize(m.imports.size());
  for (const auto& im : m.imports) {
    w.WriteString(im.path);
    w.WriteString(im.alias);
    w.WriteSpan(im.span);
    WriteTargetPreds(im.target_conditions);
    w.WriteBool(im.public_symbol);
    w.WriteString(im.c_header);
  }
  w.VecSize(m.structures.size());
  for (const auto& st : m.structures) {
    w.WriteSpan(st.span);
    w.WriteSpan(st.doc);
    w.VecSize(st.fields.size());
    for (const auto& fld : st.fields) {
      WriteField(fld);
    }
    WriteGenericParams(st.generics);
    w.VecSize(st.written_fields.size());
    for (const auto& wf : st.written_fields) {
      WriteType(wf);
    }
    w.VecSize(st.instance_args.size());
    for (const auto& ia : st.instance_args) {
      WriteType(ia);
    }
    WriteTargetPreds(st.target_conditions);
    WriteBuiltinAnns(st.annotations);
    WriteUserAnns(st.user_annotations);
    w.WriteU8(st.meta_annotation_targets);
    w.VecSize(st.c_enum_members.size());
    for (const auto& cm : st.c_enum_members) {
      w.WriteString(cm.name);
      w.WriteString(cm.value);
      w.WriteSpan(cm.span);
    }
    w.VecSize(st.linear_consumers.size());
    for (const auto& lc : st.linear_consumers) {
      w.WriteString(lc);
    }
    w.WriteString(st.name);
    w.WriteString(st.module_name);
    WriteType(st.type);
    uint32_t sflags = 0;
    auto sbit = [&](unsigned bit, bool v) {
      if (v) {
        sflags |= (uint32_t{1} << bit);
      }
    };
    sbit(0, st.public_symbol);
    sbit(1, st.root_made);
    sbit(2, st.non_root_used);
    sbit(3, st.poisoned);
    sbit(4, st.placeholder);
    sbit(5, st.c_layout);
    sbit(6, st.reflect);
    sbit(7, st.c_union);
    sbit(8, st.ref_struct);
    sbit(9, st.tuple);
    sbit(10, st.linear);
    sbit(11, st.closure_mutable);
    sbit(12, st.closure_once);
    sbit(13, st.distinct);
    sbit(14, st.c_enum);
    sbit(15, st.c_opaque);
    sbit(16, st.unsafe_share);
    sbit(17, st.unsafe_transfer);
    sbit(18, st.unsafe_reload_safe);
    w.WriteU32(sflags);
    w.VecSize(st.share_needs.size());
    for (const uint8_t x : st.share_needs) {
      w.WriteU8(x);
    }
    w.VecSize(st.transfer_needs.size());
    for (const uint8_t x : st.transfer_needs) {
      w.WriteU8(x);
    }
    w.VecSize(st.reload_safe_needs.size());
    for (const uint8_t x : st.reload_safe_needs) {
      w.WriteU8(x);
    }
  }
  w.VecSize(m.enumerations.size());
  for (const auto& en : m.enumerations) {
    w.WriteString(en.name);
    w.WriteString(en.module_name);
    WriteType(en.type);
    w.WriteSpan(en.span);
    w.WriteBool(en.public_symbol);
    WriteOptType(en.repr_type);
    w.WriteSpan(en.repr_span);
    w.VecSize(en.variants.size());
    for (const auto& v : en.variants) {
      w.WriteString(v.name);
      w.WriteSpan(v.span);
      w.VecSize(v.fields.size());
      for (const auto& fld : v.fields) {
        WriteField(fld);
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
    WriteBuiltinAnns(en.annotations);
    WriteUserAnns(en.user_annotations);
    WriteGenericParams(en.generics);
    w.VecSize(en.written_fields.size());
    for (const auto& wf : en.written_fields) {
      w.VecSize(wf.size());
      for (const auto& t : wf) {
        WriteType(t);
      }
    }
    WriteTargetPreds(en.target_conditions);
    uint16_t eflags = 0;
    if (en.ref_enum) {
      eflags |= (1u << 0);
    }
    if (en.linear) {
      eflags |= (1u << 1);
    }
    if (en.poisoned) {
      eflags |= (1u << 2);
    }
    if (en.placeholder) {
      eflags |= (1u << 3);
    }
    if (en.unsafe_share) {
      eflags |= (1u << 4);
    }
    if (en.unsafe_transfer) {
      eflags |= (1u << 5);
    }
    if (en.unsafe_reload_safe) {
      eflags |= (1u << 6);
    }
    w.WriteU16(eflags);
    w.WriteSpan(en.doc);
    w.VecSize(en.share_needs.size());
    for (const uint8_t x : en.share_needs) {
      w.WriteU8(x);
    }
    w.VecSize(en.transfer_needs.size());
    for (const uint8_t x : en.transfer_needs) {
      w.WriteU8(x);
    }
    w.VecSize(en.reload_safe_needs.size());
    for (const uint8_t x : en.reload_safe_needs) {
      w.WriteU8(x);
    }
  }
  w.VecSize(m.globals.size());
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
    uint8_t gflags = 0;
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
    w.WriteU8(gflags);
  }
  w.VecSize(m.interfaces.size());
  for (const auto& iface : m.interfaces) {
    w.WriteString(iface.name);
    w.WriteString(iface.module_name);
    w.WriteSpan(iface.span);
    w.WriteBool(iface.public_symbol);
    WriteGenericParams(iface.generics);
    w.VecSize(iface.requirements.size());
    for (const auto& req : iface.requirements) {
      WriteFunction(req);
    }
    w.VecSize(iface.types.size());
    for (const auto& at : iface.types) {
      WriteAssocType(at);
    }
    w.VecSize(iface.constants.size());
    for (const auto& ac : iface.constants) {
      w.WriteString(ac.name);
      WriteType(ac.type);
      w.WriteSpan(ac.span);
      w.WriteSpan(ac.doc);
      w.WriteBool(ac.head != std::string::npos);
      if (ac.head != std::string::npos) {
        w.WriteVarUint(ac.head);
      }
      WriteOptType(ac.resolved);
    }
    WriteTargetPreds(iface.target_conditions);
    w.WriteBool(iface.poisoned);
    w.WriteBool(iface.placeholder);
    w.WriteBool(iface.unsafe_interface);
    w.WriteSpan(iface.doc);
    WriteBuiltinAnns(iface.annotations);
  }
  w.VecSize(m.std_only.size());
  for (const auto& pr : m.std_only) {
    w.WriteString(pr.first);
    w.WriteSpan(pr.second);
  }
  w.VecSize(m.pkg_only.size());
  for (const auto& pr : m.pkg_only) {
    w.WriteString(pr.first);
    w.WriteSpan(pr.second);
  }
  w.VecSize(m.conformances.size());
  for (const auto& cd : m.conformances) {
    WriteType(cd.interface_type);
    WriteType(cd.target);
    w.WriteSpan(cd.span);
    w.WriteSpan(cd.interface_span);
    w.WriteSpan(cd.target_span);
    w.WriteSpan(cd.statement_span);
    w.WriteBool(cd.unsafe_marker);
    w.WriteBool(cd.negated);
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
  w.VecSize(m.associated_definitions.size());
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
  w.VecSize(m.explicit_owner_args.size());
  for (const auto& eo : m.explicit_owner_args) {
    w.WriteString(eo.owner);
    w.WriteString(eo.suggestion);
    w.WriteSpan(eo.span);
    w.VecSize(eo.respell.size());
    for (const auto& r : eo.respell) {
      w.WriteString(r);
    }
  }
  w.VecSize(m.static_asserts.size());
  for (const auto& sa : m.static_asserts) {
    WriteOptExpr(sa.expr.get());
    w.WriteSpan(sa.span);
    WriteTargetPreds(sa.target_conditions);
  }
  w.VecSize(m.condition_inputs.size());
  for (const auto& ci : m.condition_inputs) {
    w.WriteString(ci);
  }
  WriteTargetPreds(m.target_conditions);

  // Node pointer fixups (`embeds` and `condition_blocks`).
  w.VecSize(m.embeds.size());
  for (const auto& em : m.embeds) {
    w.WriteVarUint(em.start);
    w.WriteBool(em.node != nullptr);
    if (em.node) {
      const auto it = w.expr_ids_.find(em.node);
      if (it == w.expr_ids_.end()) {
        w.Fail();
        return;
      }
      w.WriteVarUint(it->second);
    }
  }
  w.VecSize(m.condition_blocks.size());
  for (const auto& cb : m.condition_blocks) {
    WriteTargetPreds(cb.conditions);
    w.WriteVarUint(cb.start);
    w.WriteBool(cb.block != nullptr);
    if (cb.block) {
      const auto it = w.stmt_ids_.find(cb.block);
      if (it == w.stmt_ids_.end()) {
        w.Fail();
        return;
      }
      w.WriteVarUint(it->second);
    }
    w.WriteBool(cb.match != nullptr);
    if (cb.match) {
      const auto it = w.expr_ids_.find(cb.match);
      if (it == w.expr_ids_.end()) {
        w.Fail();
        return;
      }
      w.WriteVarUint(it->second);
    }
    w.WriteBool(cb.arm != nullptr);
    if (cb.arm) {
      const auto it = w.arm_ids_.find(cb.arm);
      if (it == w.arm_ids_.end()) {
        w.Fail();
        return;
      }
      w.WriteVarUint(it->second);
    }
  }
}

}  // namespace Agni::syntax_codec_internal
