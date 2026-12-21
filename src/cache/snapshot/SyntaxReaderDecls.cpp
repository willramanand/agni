#include "cache/snapshot/SyntaxReaderInternal.hpp"

#include <cstddef>
#include <cstdint>
#include <string>

#include "cache/snapshot/SyntaxCodec.hpp"
#include "model/Declarations.hpp"
#include "model/Module.hpp"

namespace Agni::syntax_codec_internal {

void AstDecoder::ReadField(Field& f) {
  f.m_Name = r.ReadString();
  ReadType(f.m_Type);
  f.m_Span = r.ReadSpan();
  f.m_PublicSymbol = r.ReadBool();
  f.m_PackageOnly = r.ReadBool();
  f.m_Doc = r.ReadSpan();
  ReadBuiltinAnns(f.m_Annotations);
  ReadUserAnns(f.m_UserAnnotations);
  f.m_HasDefault = r.ReadBool();
}

void AstDecoder::ReadAssocType(AssociatedType& at) {
  at.m_Name = r.ReadString();
  ReadOptType(at.m_Type);
  at.m_Span = r.ReadSpan();
  ReadOptType(at.m_Resolved);
  at.m_Ref = r.ReadBool();
  at.m_Doc = r.ReadSpan();
  if (r.ReadBool()) {
    const uint64_t h = r.ReadVarUint();
    if (r.failed_ || h > r.source_size_) {
      r.Fail();
      return;
    }
    at.m_Head = static_cast<size_t>(h);
  } else {
    at.m_Head = std::string::npos;
  }
  ReadGenericParams(at.m_Bound);
  at.m_BoundResolved = r.ReadBool();
}

void AstDecoder::ReadModule(Module& m) {
  m.m_Name = r.ReadString();
  m.m_DeclaredStdRoot = r.ReadSpan();
  m.m_Doc = r.ReadSpan();
  m.m_Inactive = r.ReadBool();

  const size_t fnn = r.Count(kAstCodecMaxVecItems, 16);
  if (r.failed_) {
    return;
  }
  m.m_Functions.resize(fnn);
  for (size_t i = 0; i < fnn; ++i) {
    ReadFunction(m.m_Functions[i]);
    if (r.failed_) {
      return;
    }
  }
  const size_t cn = r.Count(kAstCodecMaxVecItems, 8);
  if (r.failed_) {
    return;
  }
  m.m_Constants.resize(cn);
  for (size_t i = 0; i < cn; ++i) {
    auto& c = m.m_Constants[i];
    c.m_Name = r.ReadString();
    c.m_LinkName = r.ReadString();
    ReadType(c.m_Type);
    c.m_Expr = ReadOptExpr();
    c.m_Span = r.ReadSpan();
    c.m_PublicSymbol = r.ReadBool();
    c.m_Symbol = static_cast<int>(r.ReadVarInt());
    ReadTargetPreds(c.m_TargetConditions);
    c.m_Poisoned = r.ReadBool();
    c.m_Placeholder = r.ReadBool();
    c.m_Late = r.ReadBool();
    c.m_Doc = r.ReadSpan();
    if (r.failed_) {
      return;
    }
  }
  const size_t an = r.Count(kAstCodecMaxVecItems, 8);
  if (r.failed_) {
    return;
  }
  m.m_Aliases.resize(an);
  for (size_t i = 0; i < an; ++i) {
    auto& a = m.m_Aliases[i];
    a.m_Name = r.ReadString();
    ReadType(a.m_Target);
    a.m_Span = r.ReadSpan();
    a.m_PublicSymbol = r.ReadBool();
    ReadTargetPreds(a.m_TargetConditions);
    ReadGenericParams(a.m_Generics);
    ReadOptType(a.m_Resolved);
    a.m_Active = r.ReadBool();
    a.m_Level = static_cast<size_t>(r.ReadVarUint());
    a.m_Depth = static_cast<size_t>(r.ReadVarUint());
    a.m_ResultPositions = static_cast<size_t>(r.ReadVarUint());
    a.m_Poisoned = r.ReadBool();
    a.m_Placeholder = r.ReadBool();
    a.m_Doc = r.ReadSpan();
    if (r.failed_) {
      return;
    }
  }
  const size_t imn = r.Count(kAstCodecMaxVecItems, 6);
  if (r.failed_) {
    return;
  }
  m.m_Imports.resize(imn);
  for (size_t i = 0; i < imn; ++i) {
    auto& im = m.m_Imports[i];
    im.m_Path = r.ReadString();
    im.m_Alias = r.ReadString();
    im.m_Span = r.ReadSpan();
    ReadTargetPreds(im.m_TargetConditions);
    im.m_PublicSymbol = r.ReadBool();
    im.m_CHeader = r.ReadString();
    if (r.failed_) {
      return;
    }
  }
  const size_t sn = r.Count(kAstCodecMaxVecItems, 16);
  if (r.failed_) {
    return;
  }
  m.m_Structures.resize(sn);
  for (size_t i = 0; i < sn; ++i) {
    auto& st = m.m_Structures[i];
    st.m_Span = r.ReadSpan();
    st.m_Doc = r.ReadSpan();
    const size_t fldn = r.Count(kAstCodecMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    st.m_Fields.resize(fldn);
    for (size_t j = 0; j < fldn; ++j) {
      ReadField(st.m_Fields[j]);
      if (r.failed_) {
        return;
      }
    }
    ReadGenericParams(st.m_Generics);
    const size_t wfn = r.Count(kAstCodecMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    st.m_WrittenFields.resize(wfn);
    for (size_t j = 0; j < wfn; ++j) {
      ReadType(st.m_WrittenFields[j]);
    }
    const size_t ian = r.Count(kAstCodecMaxVecItems, 3);
    if (r.failed_) {
      return;
    }
    st.m_InstanceArgs.resize(ian);
    for (size_t j = 0; j < ian; ++j) {
      ReadType(st.m_InstanceArgs[j]);
    }
    ReadTargetPreds(st.m_TargetConditions);
    ReadBuiltinAnns(st.m_Annotations);
    ReadUserAnns(st.m_UserAnnotations);
    st.m_MetaAnnotationTargets = r.ReadU8();
    const size_t cmn = r.Count(kAstCodecMaxVecItems, 4);
    if (r.failed_) {
      return;
    }
    st.m_CEnumMembers.resize(cmn);
    for (size_t j = 0; j < cmn; ++j) {
      st.m_CEnumMembers[j].m_Name = r.ReadString();
      st.m_CEnumMembers[j].m_Value = r.ReadString();
      st.m_CEnumMembers[j].m_Span = r.ReadSpan();
    }
    const size_t lcn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    st.m_LinearConsumers.resize(lcn);
    for (size_t j = 0; j < lcn; ++j) {
      st.m_LinearConsumers[j] = r.ReadString();
    }
    st.m_Name = r.ReadString();
    st.m_ModuleName = r.ReadString();
    ReadType(st.m_Type);
    const uint32_t sflags = r.ReadU32();
    auto sbit = [&](unsigned bit) noexcept {
      return (sflags & (uint32_t{1} << bit)) != 0;
    };
    st.m_PublicSymbol = sbit(0);
    st.m_RootMade = sbit(1);
    st.m_NonRootUsed = sbit(2);
    st.m_Poisoned = sbit(3);
    st.m_Placeholder = sbit(4);
    st.m_CLayout = sbit(5);
    st.m_Reflect = sbit(6);
    st.m_CUnion = sbit(7);
    st.m_RefStruct = sbit(8);
    st.m_Tuple = sbit(9);
    st.m_Linear = sbit(10);
    st.m_ClosureMutable = sbit(11);
    st.m_ClosureOnce = sbit(12);
    st.m_Distinct = sbit(13);
    st.m_CEnum = sbit(14);
    st.m_COpaque = sbit(15);
    st.m_UnsafeShare = sbit(16);
    st.m_UnsafeTransfer = sbit(17);
    st.m_UnsafeReloadSafe = sbit(18);
    const size_t shn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    st.m_ShareNeeds.resize(shn);
    for (size_t j = 0; j < shn; ++j) {
      st.m_ShareNeeds[j] = r.ReadU8();
    }
    const size_t trn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    st.m_TransferNeeds.resize(trn);
    for (size_t j = 0; j < trn; ++j) {
      st.m_TransferNeeds[j] = r.ReadU8();
    }
    const size_t rsn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    st.m_ReloadSafeNeeds.resize(rsn);
    for (size_t j = 0; j < rsn; ++j) {
      st.m_ReloadSafeNeeds[j] = r.ReadU8();
    }
    if (r.failed_) {
      return;
    }
  }
  const size_t enn = r.Count(kAstCodecMaxVecItems, 16);
  if (r.failed_) {
    return;
  }
  m.m_Enumerations.resize(enn);
  for (size_t i = 0; i < enn; ++i) {
    auto& en = m.m_Enumerations[i];
    en.m_Name = r.ReadString();
    en.m_ModuleName = r.ReadString();
    ReadType(en.m_Type);
    en.m_Span = r.ReadSpan();
    en.m_PublicSymbol = r.ReadBool();
    ReadOptType(en.m_ReprType);
    en.m_ReprSpan = r.ReadSpan();
    const size_t vn = r.Count(kAstCodecMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    en.m_Variants.resize(vn);
    for (size_t j = 0; j < vn; ++j) {
      auto& v = en.m_Variants[j];
      v.m_Name = r.ReadString();
      v.m_Span = r.ReadSpan();
      const size_t fldn = r.Count(kAstCodecMaxVecItems, 8);
      if (r.failed_) {
        return;
      }
      v.m_Fields.resize(fldn);
      for (size_t k = 0; k < fldn; ++k) {
        ReadField(v.m_Fields[k]);
        if (r.failed_) {
          return;
        }
      }
      v.m_Doc = r.ReadSpan();
      v.m_Wraps = r.ReadBool();
      ReadTargetPreds(v.m_TargetConditions);
      v.m_Inactive = r.ReadBool();
      ReadUserAnns(v.m_UserAnnotations);
      if (r.ReadBool()) {
        v.m_Discriminant = ReadSharedExpr();
      }
      v.m_HasDiscriminant = r.ReadBool();
      v.m_DiscriminantValue = r.ReadWide();
      if (r.failed_) {
        return;
      }
    }
    ReadBuiltinAnns(en.m_Annotations);
    ReadUserAnns(en.m_UserAnnotations);
    ReadGenericParams(en.m_Generics);
    const size_t wfn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    en.m_WrittenFields.resize(wfn);
    for (size_t j = 0; j < wfn; ++j) {
      const size_t tn = r.Count(kAstCodecMaxVecItems, 3);
      if (r.failed_) {
        return;
      }
      en.m_WrittenFields[j].resize(tn);
      for (size_t k = 0; k < tn; ++k) {
        ReadType(en.m_WrittenFields[j][k]);
      }
    }
    ReadTargetPreds(en.m_TargetConditions);
    const uint16_t eflags = r.ReadU16();
    en.m_RefEnum = (eflags & (1u << 0)) != 0;
    en.m_Linear = (eflags & (1u << 1)) != 0;
    en.m_Poisoned = (eflags & (1u << 2)) != 0;
    en.m_Placeholder = (eflags & (1u << 3)) != 0;
    en.m_UnsafeShare = (eflags & (1u << 4)) != 0;
    en.m_UnsafeTransfer = (eflags & (1u << 5)) != 0;
    en.m_UnsafeReloadSafe = (eflags & (1u << 6)) != 0;
    en.m_Doc = r.ReadSpan();
    const size_t shn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    en.m_ShareNeeds.resize(shn);
    for (size_t j = 0; j < shn; ++j) {
      en.m_ShareNeeds[j] = r.ReadU8();
    }
    const size_t trn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    en.m_TransferNeeds.resize(trn);
    for (size_t j = 0; j < trn; ++j) {
      en.m_TransferNeeds[j] = r.ReadU8();
    }
    const size_t rsn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    en.m_ReloadSafeNeeds.resize(rsn);
    for (size_t j = 0; j < rsn; ++j) {
      en.m_ReloadSafeNeeds[j] = r.ReadU8();
    }
    if (r.failed_) {
      return;
    }
  }
  const size_t gn = r.Count(kAstCodecMaxVecItems, 12);
  if (r.failed_) {
    return;
  }
  m.m_Globals.resize(gn);
  for (size_t i = 0; i < gn; ++i) {
    auto& g = m.m_Globals[i];
    g.m_Name = r.ReadString();
    g.m_Span = r.ReadSpan();
    ReadOptType(g.m_Annotation);
    g.m_Initializer = ReadOptExpr();
    ReadType(g.m_Type);
    g.m_LinkName = r.ReadString();
    ReadTargetPreds(g.m_TargetConditions);
    ReadBuiltinAnns(g.m_Annotations);
    ReadUserAnns(g.m_UserAnnotations);
    g.m_MetaAnnotationTargets = r.ReadU8();
    g.m_Doc = r.ReadSpan();
    const uint8_t gflags = r.ReadU8();
    g.m_MutableBinding = (gflags & (1u << 0)) != 0;
    g.m_PublicSymbol = (gflags & (1u << 1)) != 0;
    g.m_CExtern = (gflags & (1u << 2)) != 0;
    g.m_Dllimport = (gflags & (1u << 3)) != 0;
    g.m_Poisoned = (gflags & (1u << 4)) != 0;
    g.m_IsStatic = (gflags & (1u << 5)) != 0;
    g.m_Writable = (gflags & (1u << 6)) != 0;
    g.m_PerThread = (gflags & (1u << 7)) != 0;
    if (r.failed_) {
      return;
    }
  }
  const size_t ifn = r.Count(kAstCodecMaxVecItems, 12);
  if (r.failed_) {
    return;
  }
  m.m_Interfaces.resize(ifn);
  for (size_t i = 0; i < ifn; ++i) {
    auto& iface = m.m_Interfaces[i];
    iface.m_Name = r.ReadString();
    iface.m_ModuleName = r.ReadString();
    iface.m_Span = r.ReadSpan();
    iface.m_PublicSymbol = r.ReadBool();
    ReadGenericParams(iface.m_Generics);
    const size_t rqn = r.Count(kAstCodecMaxVecItems, 16);
    if (r.failed_) {
      return;
    }
    iface.m_Requirements.resize(rqn);
    for (size_t j = 0; j < rqn; ++j) {
      ReadFunction(iface.m_Requirements[j]);
      if (r.failed_) {
        return;
      }
    }
    const size_t atn = r.Count(kAstCodecMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    iface.m_Types.resize(atn);
    for (size_t j = 0; j < atn; ++j) {
      ReadAssocType(iface.m_Types[j]);
      if (r.failed_) {
        return;
      }
    }
    const size_t acn = r.Count(kAstCodecMaxVecItems, 8);
    if (r.failed_) {
      return;
    }
    iface.m_Constants.resize(acn);
    for (size_t j = 0; j < acn; ++j) {
      auto& ac = iface.m_Constants[j];
      ac.m_Name = r.ReadString();
      ReadType(ac.m_Type);
      ac.m_Span = r.ReadSpan();
      ac.m_Doc = r.ReadSpan();
      if (r.ReadBool()) {
        const uint64_t h = r.ReadVarUint();
        if (r.failed_ || h > r.source_size_) {
          r.Fail();
          return;
        }
        ac.m_Head = static_cast<size_t>(h);
      } else {
        ac.m_Head = std::string::npos;
      }
      ReadOptType(ac.m_Resolved);
    }
    ReadTargetPreds(iface.m_TargetConditions);
    iface.m_Poisoned = r.ReadBool();
    iface.m_Placeholder = r.ReadBool();
    iface.m_UnsafeInterface = r.ReadBool();
    iface.m_Doc = r.ReadSpan();
    ReadBuiltinAnns(iface.m_Annotations);
    if (r.failed_) {
      return;
    }
  }
  const size_t son = r.Count(kAstCodecMaxVecItems, 3);
  if (r.failed_) {
    return;
  }
  m.m_StdOnly.resize(son);
  for (size_t i = 0; i < son; ++i) {
    m.m_StdOnly[i].first = r.ReadString();
    m.m_StdOnly[i].second = r.ReadSpan();
  }
  const size_t pon = r.Count(kAstCodecMaxVecItems, 3);
  if (r.failed_) {
    return;
  }
  m.m_PkgOnly.resize(pon);
  for (size_t i = 0; i < pon; ++i) {
    m.m_PkgOnly[i].first = r.ReadString();
    m.m_PkgOnly[i].second = r.ReadSpan();
  }
  const size_t cdn = r.Count(kAstCodecMaxVecItems, 12);
  if (r.failed_) {
    return;
  }
  m.m_Conformances.resize(cdn);
  for (size_t i = 0; i < cdn; ++i) {
    auto& cd = m.m_Conformances[i];
    ReadType(cd.m_InterfaceType);
    ReadType(cd.m_Target);
    cd.m_Span = r.ReadSpan();
    cd.m_InterfaceSpan = r.ReadSpan();
    cd.m_TargetSpan = r.ReadSpan();
    cd.m_StatementSpan = r.ReadSpan();
    cd.m_UnsafeMarker = r.ReadBool();
    cd.m_Negated = r.ReadBool();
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
    if (r.failed_) {
      return;
    }
  }
  const size_t adn = r.Count(kAstCodecMaxVecItems, 10);
  if (r.failed_) {
    return;
  }
  m.m_AssociatedDefinitions.resize(adn);
  for (size_t i = 0; i < adn; ++i) {
    auto& ad = m.m_AssociatedDefinitions[i];
    ReadType(ad.m_Owner);
    ReadOptType(ad.m_Interface);
    ad.m_Name = r.ReadString();
    ReadType(ad.m_Type);
    ad.m_Span = r.ReadSpan();
    ReadTargetPreds(ad.m_TargetConditions);
    ReadOptType(ad.m_Resolved);
    ad.m_Statement = r.ReadBool();
    ad.m_Poisoned = r.ReadBool();
    if (r.failed_) {
      return;
    }
  }
  const size_t eon = r.Count(kAstCodecMaxVecItems, 5);
  if (r.failed_) {
    return;
  }
  m.m_ExplicitOwnerArgs.resize(eon);
  for (size_t i = 0; i < eon; ++i) {
    auto& eo = m.m_ExplicitOwnerArgs[i];
    eo.m_Owner = r.ReadString();
    eo.m_Suggestion = r.ReadString();
    eo.m_Span = r.ReadSpan();
    const size_t rpn = r.Count(kAstCodecMaxVecItems, 1);
    if (r.failed_) {
      return;
    }
    eo.m_Respell.resize(rpn);
    for (size_t j = 0; j < rpn; ++j) {
      eo.m_Respell[j] = r.ReadString();
    }
  }
  const size_t san = r.Count(kAstCodecMaxVecItems, 4);
  if (r.failed_) {
    return;
  }
  m.m_StaticAsserts.resize(san);
  for (size_t i = 0; i < san; ++i) {
    m.m_StaticAsserts[i].m_Expr = ReadOptExpr();
    m.m_StaticAsserts[i].m_Span = r.ReadSpan();
    ReadTargetPreds(m.m_StaticAsserts[i].m_TargetConditions);
    if (r.failed_) {
      return;
    }
  }
  const size_t cin = r.Count(kAstCodecMaxVecItems, 1);
  if (r.failed_) {
    return;
  }
  m.m_ConditionInputs.resize(cin);
  for (size_t i = 0; i < cin; ++i) {
    m.m_ConditionInputs[i] = r.ReadString();
  }
  ReadTargetPreds(m.m_TargetConditions);

  const size_t emn = r.Count(kAstCodecMaxVecItems, 2);
  if (r.failed_) {
    return;
  }
  m.m_Embeds.resize(emn);
  for (size_t i = 0; i < emn; ++i) {
    const uint64_t start = r.ReadVarUint();
    if (r.failed_ || start > r.source_size_) {
      r.Fail();
      return;
    }
    m.m_Embeds[i].m_Start = static_cast<size_t>(start);
    if (r.ReadBool()) {
      const uint64_t id = r.ReadVarUint();
      if (r.failed_ || id >= r.expr_by_id_.size()) {
        r.Fail();
        return;
      }
      m.m_Embeds[i].m_Node = r.expr_by_id_[static_cast<size_t>(id)];
    } else {
      m.m_Embeds[i].m_Node = nullptr;
    }
  }

  const size_t cbn = r.Count(kAstCodecMaxVecItems, 5);
  if (r.failed_) {
    return;
  }
  m.m_ConditionBlocks.resize(cbn);
  for (size_t i = 0; i < cbn; ++i) {
    auto& cb = m.m_ConditionBlocks[i];
    ReadTargetPreds(cb.m_Conditions);
    const uint64_t start = r.ReadVarUint();
    if (r.failed_ || start > r.source_size_) {
      r.Fail();
      return;
    }
    cb.m_Start = static_cast<size_t>(start);
    if (r.ReadBool()) {
      const uint64_t id = r.ReadVarUint();
      if (r.failed_ || id >= r.stmt_by_id_.size()) {
        r.Fail();
        return;
      }
      cb.m_Block = r.stmt_by_id_[static_cast<size_t>(id)];
    }
    if (r.ReadBool()) {
      const uint64_t id = r.ReadVarUint();
      if (r.failed_ || id >= r.expr_by_id_.size()) {
        r.Fail();
        return;
      }
      cb.m_Match = r.expr_by_id_[static_cast<size_t>(id)];
    }
    if (r.ReadBool()) {
      const uint64_t id = r.ReadVarUint();
      if (r.failed_ || id >= r.arm_by_id_.size()) {
        r.Fail();
        return;
      }
      cb.m_Arm = r.arm_by_id_[static_cast<size_t>(id)];
    }
  }
}

}  // namespace Agni::syntax_codec_internal
