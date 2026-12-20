#include "cache/snapshot/SyntaxReaderInternal.hpp"

#include <cstddef>
#include <cstdint>
#include <string>

#include "cache/snapshot/syntax_codec.h"
#include "model/Declarations.hpp"
#include "model/Module.hpp"

namespace Agni::syntax_codec_internal {

void AstDecoder::ReadField(Field& f) {
  f.name = r.ReadString();
  ReadType(f.type);
  f.span = r.ReadSpan();
  f.public_symbol = r.ReadBool();
  f.package_only = r.ReadBool();
  f.doc = r.ReadSpan();
  ReadBuiltinAnns(f.annotations);
  ReadUserAnns(f.user_annotations);
  f.has_default = r.ReadBool();
}

void AstDecoder::ReadAssocType(AssociatedType& at) {
  at.name = r.ReadString();
  ReadOptType(at.type);
  at.span = r.ReadSpan();
  ReadOptType(at.resolved);
  at.ref = r.ReadBool();
  at.doc = r.ReadSpan();
  if (r.ReadBool()) {
    const uint64_t h = r.ReadVarUint();
    if (r.failed_ || h > r.source_size_) {
      r.Fail();
      return;
    }
    at.head = static_cast<size_t>(h);
  } else {
    at.head = std::string::npos;
  }
  ReadGenericParams(at.bound);
  at.bound_resolved = r.ReadBool();
}

void AstDecoder::ReadModule(Module& m) {
  m.name = r.ReadString();
  m.declared_std_root = r.ReadSpan();
  m.doc = r.ReadSpan();
  m.inactive = r.ReadBool();

  const size_t fnn = r.Count(kAstCodecMaxVecItems, 16);
  if (r.failed_) {
    return;
  }
  m.functions.resize(fnn);
  for (size_t i = 0; i < fnn; ++i) {
    ReadFunction(m.functions[i]);
    if (r.failed_) {
      return;
    }
  }
  const size_t cn = r.Count(kAstCodecMaxVecItems, 8);
  if (r.failed_) {
    return;
  }
  m.constants.resize(cn);
  for (size_t i = 0; i < cn; ++i) {
    auto& c = m.constants[i];
    c.name = r.ReadString();
    c.link_name = r.ReadString();
    ReadType(c.type);
    c.expr = ReadOptExpr();
    c.span = r.ReadSpan();
    c.public_symbol = r.ReadBool();
    c.symbol = static_cast<int>(r.ReadVarInt());
    ReadTargetPreds(c.target_conditions);
    c.poisoned = r.ReadBool();
    c.placeholder = r.ReadBool();
    c.late = r.ReadBool();
    c.doc = r.ReadSpan();
    if (r.failed_) {
      return;
    }
  }
  const size_t an = r.Count(kAstCodecMaxVecItems, 8);
  if (r.failed_) {
    return;
  }
  m.aliases.resize(an);
  for (size_t i = 0; i < an; ++i) {
    auto& a = m.aliases[i];
    a.name = r.ReadString();
    ReadType(a.target);
    a.span = r.ReadSpan();
    a.public_symbol = r.ReadBool();
    ReadTargetPreds(a.target_conditions);
    ReadGenericParams(a.generics);
    ReadOptType(a.resolved);
    a.active = r.ReadBool();
    a.level = static_cast<size_t>(r.ReadVarUint());
    a.depth = static_cast<size_t>(r.ReadVarUint());
    a.result_positions = static_cast<size_t>(r.ReadVarUint());
    a.poisoned = r.ReadBool();
    a.placeholder = r.ReadBool();
    a.doc = r.ReadSpan();
    if (r.failed_) {
      return;
    }
  }
  const size_t imn = r.Count(kAstCodecMaxVecItems, 6);
  if (r.failed_) {
    return;
  }
  m.imports.resize(imn);
  for (size_t i = 0; i < imn; ++i) {
    auto& im = m.imports[i];
    im.path = r.ReadString();
    im.alias = r.ReadString();
    im.span = r.ReadSpan();
    ReadTargetPreds(im.target_conditions);
    im.public_symbol = r.ReadBool();
    im.c_header = r.ReadString();
    if (r.failed_) {
      return;
    }
  }
  const size_t sn = r.Count(kAstCodecMaxVecItems, 16);
  if (r.failed_) {
    return;
  }
  m.structures.resize(sn);
  for (size_t i = 0; i < sn; ++i) {
    auto& st = m.structures[i];
    st.span = r.ReadSpan();
    st.doc = r.ReadSpan();
    const size_t fldn = r.Count(kAstCodecMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    st.fields.resize(fldn);
    for (size_t j = 0; j < fldn; ++j) {
      ReadField(st.fields[j]);
      if (r.failed_) {
        return;
      }
    }
    ReadGenericParams(st.generics);
    const size_t wfn = r.Count(kAstCodecMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    st.written_fields.resize(wfn);
    for (size_t j = 0; j < wfn; ++j) {
      ReadType(st.written_fields[j]);
    }
    const size_t ian = r.Count(kAstCodecMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    st.instance_args.resize(ian);
    for (size_t j = 0; j < ian; ++j) {
      ReadType(st.instance_args[j]);
    }
    ReadTargetPreds(st.target_conditions);
    ReadBuiltinAnns(st.annotations);
    ReadUserAnns(st.user_annotations);
    st.meta_annotation_targets = r.ReadU8();
    const size_t cmn = r.Count(kAstCodecMaxVecItems, 4);
    if (r.failed_) {
      return;
    }
    st.c_enum_members.resize(cmn);
    for (size_t j = 0; j < cmn; ++j) {
      st.c_enum_members[j].name = r.ReadString();
      st.c_enum_members[j].value = r.ReadString();
      st.c_enum_members[j].span = r.ReadSpan();
    }
    const size_t lcn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    st.linear_consumers.resize(lcn);
    for (size_t j = 0; j < lcn; ++j) {
      st.linear_consumers[j] = r.ReadString();
    }
    st.name = r.ReadString();
    st.module_name = r.ReadString();
    ReadType(st.type);
    const uint32_t sflags = r.ReadU32();
    auto sbit = [&](unsigned bit) noexcept {
      return (sflags & (uint32_t{1} << bit)) != 0;
    };
    st.public_symbol = sbit(0);
    st.root_made = sbit(1);
    st.non_root_used = sbit(2);
    st.poisoned = sbit(3);
    st.placeholder = sbit(4);
    st.c_layout = sbit(5);
    st.reflect = sbit(6);
    st.c_union = sbit(7);
    st.ref_struct = sbit(8);
    st.tuple = sbit(9);
    st.linear = sbit(10);
    st.closure_mutable = sbit(11);
    st.closure_once = sbit(12);
    st.distinct = sbit(13);
    st.c_enum = sbit(14);
    st.c_opaque = sbit(15);
    st.unsafe_share = sbit(16);
    st.unsafe_transfer = sbit(17);
    st.unsafe_reload_safe = sbit(18);
    const size_t shn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    st.share_needs.resize(shn);
    for (size_t j = 0; j < shn; ++j) {
      st.share_needs[j] = r.ReadU8();
    }
    const size_t trn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    st.transfer_needs.resize(trn);
    for (size_t j = 0; j < trn; ++j) {
      st.transfer_needs[j] = r.ReadU8();
    }
    const size_t rsn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    st.reload_safe_needs.resize(rsn);
    for (size_t j = 0; j < rsn; ++j) {
      st.reload_safe_needs[j] = r.ReadU8();
    }
    if (r.failed_) {
      return;
    }
  }
  const size_t enn = r.Count(kAstCodecMaxVecItems, 16);
  if (r.failed_) {
    return;
  }
  m.enumerations.resize(enn);
  for (size_t i = 0; i < enn; ++i) {
    auto& en = m.enumerations[i];
    en.name = r.ReadString();
    en.module_name = r.ReadString();
    ReadType(en.type);
    en.span = r.ReadSpan();
    en.public_symbol = r.ReadBool();
    ReadOptType(en.repr_type);
    en.repr_span = r.ReadSpan();
    const size_t vn = r.Count(kAstCodecMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    en.variants.resize(vn);
    for (size_t j = 0; j < vn; ++j) {
      auto& v = en.variants[j];
      v.name = r.ReadString();
      v.span = r.ReadSpan();
      const size_t fldn = r.Count(kAstCodecMaxVecItems, 8);
      if (r.failed_) {
        return;
      }
      v.fields.resize(fldn);
      for (size_t k = 0; k < fldn; ++k) {
        ReadField(v.fields[k]);
        if (r.failed_) {
          return;
        }
      }
      v.doc = r.ReadSpan();
      v.wraps = r.ReadBool();
      ReadTargetPreds(v.target_conditions);
      v.inactive = r.ReadBool();
      ReadUserAnns(v.user_annotations);
      if (r.ReadBool()) {
        v.discriminant = ReadSharedExpr();
      }
      v.has_discriminant = r.ReadBool();
      v.discriminant_value = r.ReadWide();
      if (r.failed_) {
        return;
      }
    }
    ReadBuiltinAnns(en.annotations);
    ReadUserAnns(en.user_annotations);
    ReadGenericParams(en.generics);
    const size_t wfn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    en.written_fields.resize(wfn);
    for (size_t j = 0; j < wfn; ++j) {
      const size_t tn = r.Count(kAstCodecMaxVecItems, 3);
      if (r.failed_) {
        return;
      }
      en.written_fields[j].resize(tn);
      for (size_t k = 0; k < tn; ++k) {
        ReadType(en.written_fields[j][k]);
      }
    }
    ReadTargetPreds(en.target_conditions);
    const uint16_t eflags = r.ReadU16();
    en.ref_enum = (eflags & (1u << 0)) != 0;
    en.linear = (eflags & (1u << 1)) != 0;
    en.poisoned = (eflags & (1u << 2)) != 0;
    en.placeholder = (eflags & (1u << 3)) != 0;
    en.unsafe_share = (eflags & (1u << 4)) != 0;
    en.unsafe_transfer = (eflags & (1u << 5)) != 0;
    en.unsafe_reload_safe = (eflags & (1u << 6)) != 0;
    en.doc = r.ReadSpan();
    const size_t shn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    en.share_needs.resize(shn);
    for (size_t j = 0; j < shn; ++j) {
      en.share_needs[j] = r.ReadU8();
    }
    const size_t trn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    en.transfer_needs.resize(trn);
    for (size_t j = 0; j < trn; ++j) {
      en.transfer_needs[j] = r.ReadU8();
    }
    const size_t rsn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    en.reload_safe_needs.resize(rsn);
    for (size_t j = 0; j < rsn; ++j) {
      en.reload_safe_needs[j] = r.ReadU8();
    }
    if (r.failed_) {
      return;
    }
  }
  const size_t gn = r.Count(kAstCodecMaxVecItems, 12);
  if (r.failed_) {
    return;
  }
  m.globals.resize(gn);
  for (size_t i = 0; i < gn; ++i) {
    auto& g = m.globals[i];
    g.name = r.ReadString();
    g.span = r.ReadSpan();
    ReadOptType(g.annotation);
    g.initializer = ReadOptExpr();
    ReadType(g.type);
    g.link_name = r.ReadString();
    ReadTargetPreds(g.target_conditions);
    ReadBuiltinAnns(g.annotations);
    ReadUserAnns(g.user_annotations);
    g.meta_annotation_targets = r.ReadU8();
    g.doc = r.ReadSpan();
    const uint8_t gflags = r.ReadU8();
    g.mutable_binding = (gflags & (1u << 0)) != 0;
    g.public_symbol = (gflags & (1u << 1)) != 0;
    g.c_extern = (gflags & (1u << 2)) != 0;
    g.dllimport = (gflags & (1u << 3)) != 0;
    g.poisoned = (gflags & (1u << 4)) != 0;
    g.is_static = (gflags & (1u << 5)) != 0;
    g.writable = (gflags & (1u << 6)) != 0;
    g.per_thread = (gflags & (1u << 7)) != 0;
    if (r.failed_) {
      return;
    }
  }
  const size_t ifn = r.Count(kAstCodecMaxVecItems, 12);
  if (r.failed_) {
    return;
  }
  m.interfaces.resize(ifn);
  for (size_t i = 0; i < ifn; ++i) {
    auto& iface = m.interfaces[i];
    iface.name = r.ReadString();
    iface.module_name = r.ReadString();
    iface.span = r.ReadSpan();
    iface.public_symbol = r.ReadBool();
    ReadGenericParams(iface.generics);
    const size_t rqn = r.Count(kAstCodecMaxVecItems, 16);
    if (r.failed_) {
      return;
    }
    iface.requirements.resize(rqn);
    for (size_t j = 0; j < rqn; ++j) {
      ReadFunction(iface.requirements[j]);
      if (r.failed_) {
        return;
      }
    }
    const size_t atn = r.Count(kAstCodecMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    iface.types.resize(atn);
    for (size_t j = 0; j < atn; ++j) {
      ReadAssocType(iface.types[j]);
      if (r.failed_) {
        return;
      }
    }
    const size_t acn = r.Count(kAstCodecMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    iface.constants.resize(acn);
    for (size_t j = 0; j < acn; ++j) {
      auto& ac = iface.constants[j];
      ac.name = r.ReadString();
      ReadType(ac.type);
      ac.span = r.ReadSpan();
      ac.doc = r.ReadSpan();
      if (r.ReadBool()) {
        const uint64_t h = r.ReadVarUint();
        if (r.failed_ || h > r.source_size_) {
          r.Fail();
          return;
        }
        ac.head = static_cast<size_t>(h);
      } else {
        ac.head = std::string::npos;
      }
      ReadOptType(ac.resolved);
    }
    ReadTargetPreds(iface.target_conditions);
    iface.poisoned = r.ReadBool();
    iface.placeholder = r.ReadBool();
    iface.unsafe_interface = r.ReadBool();
    iface.doc = r.ReadSpan();
    ReadBuiltinAnns(iface.annotations);
    if (r.failed_) {
      return;
    }
  }
  const size_t son = r.Count(kAstCodecMaxVecItems, 3);
  if (r.failed_) {
    return;
  }
  m.std_only.resize(son);
  for (size_t i = 0; i < son; ++i) {
    m.std_only[i].first = r.ReadString();
    m.std_only[i].second = r.ReadSpan();
  }
  const size_t pon = r.Count(kAstCodecMaxVecItems, 3);
  if (r.failed_) {
    return;
  }
  m.pkg_only.resize(pon);
  for (size_t i = 0; i < pon; ++i) {
    m.pkg_only[i].first = r.ReadString();
    m.pkg_only[i].second = r.ReadSpan();
  }
  const size_t cdn = r.Count(kAstCodecMaxVecItems, 12);
  if (r.failed_) {
    return;
  }
  m.conformances.resize(cdn);
  for (size_t i = 0; i < cdn; ++i) {
    auto& cd = m.conformances[i];
    ReadType(cd.interface_type);
    ReadType(cd.target);
    cd.span = r.ReadSpan();
    cd.interface_span = r.ReadSpan();
    cd.target_span = r.ReadSpan();
    cd.statement_span = r.ReadSpan();
    cd.unsafe_marker = r.ReadBool();
    cd.negated = r.ReadBool();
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
    if (r.failed_) {
      return;
    }
  }
  const size_t adn = r.Count(kAstCodecMaxVecItems, 10);
  if (r.failed_) {
    return;
  }
  m.associated_definitions.resize(adn);
  for (size_t i = 0; i < adn; ++i) {
    auto& ad = m.associated_definitions[i];
    ReadType(ad.owner);
    ReadOptType(ad.interface);
    ad.name = r.ReadString();
    ReadType(ad.type);
    ad.span = r.ReadSpan();
    ReadTargetPreds(ad.target_conditions);
    ReadOptType(ad.resolved);
    ad.statement = r.ReadBool();
    ad.poisoned = r.ReadBool();
    if (r.failed_) {
      return;
    }
  }
  const size_t eon = r.Count(kAstCodecMaxVecItems, 5);
  if (r.failed_) {
    return;
  }
  m.explicit_owner_args.resize(eon);
  for (size_t i = 0; i < eon; ++i) {
    auto& eo = m.explicit_owner_args[i];
    eo.owner = r.ReadString();
    eo.suggestion = r.ReadString();
    eo.span = r.ReadSpan();
    const size_t rpn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    eo.respell.resize(rpn);
    for (size_t j = 0; j < rpn; ++j) {
      eo.respell[j] = r.ReadString();
    }
  }
  const size_t san = r.Count(kAstCodecMaxVecItems, 4);
  if (r.failed_) {
    return;
  }
  m.static_asserts.resize(san);
  for (size_t i = 0; i < san; ++i) {
    m.static_asserts[i].expr = ReadOptExpr();
    m.static_asserts[i].span = r.ReadSpan();
    ReadTargetPreds(m.static_asserts[i].target_conditions);
    if (r.failed_) {
      return;
    }
  }
  const size_t cin = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  m.condition_inputs.resize(cin);
  for (size_t i = 0; i < cin; ++i) {
    m.condition_inputs[i] = r.ReadString();
  }
  ReadTargetPreds(m.target_conditions);

  const size_t emn = r.Count(kAstCodecMaxVecItems, 2);
  if (r.failed_) {
    return;
  }
  m.embeds.resize(emn);
  for (size_t i = 0; i < emn; ++i) {
    const uint64_t start = r.ReadVarUint();
    if (r.failed_ || start > r.source_size_) {
      r.Fail();
      return;
    }
    m.embeds[i].start = static_cast<size_t>(start);
    if (r.ReadBool()) {
      const uint64_t id = r.ReadVarUint();
      if (r.failed_ || id >= r.expr_by_id_.size()) {
        r.Fail();
        return;
      }
      m.embeds[i].node = r.expr_by_id_[static_cast<size_t>(id)];
    } else {
      m.embeds[i].node = nullptr;
    }
  }

  const size_t cbn = r.Count(kAstCodecMaxVecItems, 5);
  if (r.failed_) {
    return;
  }
  m.condition_blocks.resize(cbn);
  for (size_t i = 0; i < cbn; ++i) {
    auto& cb = m.condition_blocks[i];
    ReadTargetPreds(cb.conditions);
    const uint64_t start = r.ReadVarUint();
    if (r.failed_ || start > r.source_size_) {
      r.Fail();
      return;
    }
    cb.start = static_cast<size_t>(start);
    if (r.ReadBool()) {
      const uint64_t id = r.ReadVarUint();
      if (r.failed_ || id >= r.stmt_by_id_.size()) {
        r.Fail();
        return;
      }
      cb.block = r.stmt_by_id_[static_cast<size_t>(id)];
    }
    if (r.ReadBool()) {
      const uint64_t id = r.ReadVarUint();
      if (r.failed_ || id >= r.expr_by_id_.size()) {
        r.Fail();
        return;
      }
      cb.match = r.expr_by_id_[static_cast<size_t>(id)];
    }
    if (r.ReadBool()) {
      const uint64_t id = r.ReadVarUint();
      if (r.failed_ || id >= r.arm_by_id_.size()) {
        r.Fail();
        return;
      }
      cb.arm = r.arm_by_id_[static_cast<size_t>(id)];
    }
  }
}

}  // namespace Agni::syntax_codec_internal
