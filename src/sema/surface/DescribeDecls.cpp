#include "sema/surface/DescribeInternal.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "language/Capabilities.hpp"
#include "model/Annotation.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Interface.hpp"
#include "model/Module.hpp"
#include "model/Projection.hpp"
#include "model/QualifiedMember.hpp"
#include "model/Type.hpp"
#include "target.hpp"

namespace Agni {

std::string InterfaceText(const Module& module) {
  std::string out;
  out.reserve(512 + module.m_Functions.size() * 128 +
              module.m_Structures.size() * 128 +
              module.m_Enumerations.size() * 128);
  out += module.m_Name;
  out.push_back('\n');
  // H3.1b (D693, L30): built-in directives change layout, private fields
  // included.
  const auto directives = [&](const std::vector<BuiltinAnnotation>& list) {
    for (const auto& a : list) {
      out += " @";
      out += a.m_Space;
      out += "::";
      out += a.m_Name;
      if (a.m_Number) {
        out.push_back('(');
        AppendSurfaceInt(out, *a.m_Number);
        out.push_back(')');
      } else if (a.m_Text) {
        out += "(\"";
        AppendSurfaceInt(out, a.m_Text->size());
        out.push_back(':');
        out += *a.m_Text;
        out.push_back('"');
        for (const auto& more : a.m_MoreTexts) {
          out += ",\"";
          AppendSurfaceInt(out, more.size());
          out.push_back(':');
          out += more;
          out.push_back('"');
        }
        out.push_back(')');
      }
    }
  };
  const auto user_annotations = [&](const std::vector<UserAnnotation>& list) {
    for (const auto& ua : list) {
      if (!ua.m_ResolvedStruct.empty()) {
        out += " @@";
        out += ua.m_ResolvedStruct;
        out.push_back('=');
        out += ua.m_CanonicalValue;
      }
    }
  };
  const auto caps_summary = [&](const Caps& storage, const Type& t,
                                const CapFormulas& formulas, bool is_generic) {
    out += " copyable=";
    AppendSurfaceBool(out, storage.m_Copyable);
    out += " cleanup=";
    AppendSurfaceBool(out, storage.m_Cleanup);
    out += " results=";
    AppendSurfaceBool(out, t.ContainsResult());
    out += " released_linear=";
    AppendSurfaceBool(out, storage.m_ReleasedLinear);
    out += " interior=";
    AppendSurfaceBool(out, storage.m_Interior);
    out += " borrows=";
    AppendSurfaceBool(out, storage.m_Borrows);
    out += " mutable_borrows=";
    AppendSurfaceBool(out, storage.m_MutableBorrows);
    out += " loan_drop=";
    AppendSurfaceBool(out, storage.m_LoanDrop);
    out += " share=";
    AppendSurfaceBool(out, storage.m_Share);
    out += " transfer=";
    AppendSurfaceBool(out, storage.m_Transfer);
    out += " reload_safe=";
    AppendSurfaceBool(out, storage.m_ReloadSafe);
    out += " plain=";
    AppendSurfaceBool(out, storage.m_Plain);
    out += " zero_valid=";
    AppendSurfaceBool(out, storage.m_ZeroValid);
    out += " strict_promises=";
    AppendSurfaceBool(out, k_StrictCapabilityPromises);
    if (is_generic && formulas.m_Valid) {
      out += " formulas=";
      out += formulas.CanonicalText();
    }
  };
  const auto cap_contracts = [&](const auto& decl) {
    if (decl.m_NotShare) {
      out += " !share";
    }
    if (decl.m_NotTransfer) {
      out += " !transfer";
    }
    if (decl.m_NotReloadSafe) {
      out += " !reload_safe";
    }
    if (decl.m_NotCopy) {
      out += " !copy";
    }
    if (decl.m_PromisedCopy) {
      out += " promised_copy";
      if (!decl.m_CopyNeeds.empty()) {
        out.push_back('[');
        for (const uint8_t need : decl.m_CopyNeeds) {
          AppendSurfaceInt(out, need);
          out.push_back(',');
        }
        out.push_back(']');
      }
    }
    if (decl.m_PromisedPlain) {
      out += " promised_plain";
      if (!decl.m_PlainNeeds.empty()) {
        out.push_back('[');
        for (const uint8_t need : decl.m_PlainNeeds) {
          AppendSurfaceInt(out, need);
          out.push_back(',');
        }
        out.push_back(']');
      }
    }
  };
  for (const auto& enumeration : module.m_Enumerations) {
    out += "enum ";
    out += enumeration.m_Name;
    AppendGenericNames(out, enumeration.m_Generics);
    out += " public=";
    AppendSurfaceBool(out, enumeration.m_PublicSymbol);
    caps_summary(enumeration.m_Type.Caps(), enumeration.m_Type,
                 enumeration.m_CapFormulas, !enumeration.m_Generics.empty());
    cap_contracts(enumeration);
    // D-P2.20 audit: `linear` (E0208) / `ref` (E0207) decide an importer's
    // check.
    if (enumeration.m_Linear) {
      out += " linear";
    }
    if (enumeration.m_RefEnum) {
      out += " ref";
    }
    directives(enumeration.m_Annotations);
    user_annotations(enumeration.m_UserAnnotations);
    out += " {";
    for (const auto& variant : enumeration.m_Variants) {
      // An inactive (gated off) variant keeps its tag but no importer may name
      // it.
      out += variant.m_Name;
      if (variant.m_Inactive) {
        out += " off";
      }
      user_annotations(variant.m_UserAnnotations);
      out += variant.m_Wraps ? " wraps{" : "{";
      for (const auto& field : variant.m_Fields) {
        out += field.m_Name;
        out.push_back(':');
        out += field.m_Type.m_Name.Str();
        out += " public=";
        AppendSurfaceBool(out, field.m_PublicSymbol);
        user_annotations(field.m_UserAnnotations);
        out.push_back(';');
      }
      out.push_back('}');
    }
    out += "}\n";
  }
  for (const auto& structure : module.m_Structures) {
    // Private layout dependencies also affect the representation of public
    // aggregates.
    out += "struct ";
    out += structure.m_Name;
    AppendGenericNames(out, structure.m_Generics);
    out += " public=";
    AppendSurfaceBool(out, structure.m_PublicSymbol);
    caps_summary(structure.m_Type.Caps(), structure.m_Type, structure.m_CapFormulas,
                 !structure.m_Generics.empty());
    out += " destructor=";
    AppendSurfaceBool(out, structure.m_Destructor != nullptr);
    out += " c=";  // H3.1b2: C layout is part of the ABI
    AppendSurfaceBool(out, structure.m_CLayout);
    out += " u=";
    AppendSurfaceBool(out, structure.m_CUnion);
    out += " linear=";  // DF.4a: must-consume (crux-deep-12)
    AppendSurfaceBool(out, structure.m_Linear);
    cap_contracts(structure);
    if (structure.m_Distinct) {
      out += " distinct";  // H3.1c: D is T's ABI, and no fields / initializer
                           // (D705)
    }
    // D-P2.20 audit: kinds an importer's check reads (E0207 ref storage,
    // reflect queries, opaque use), and a c enum's members, whose values an
    // importer folds (`E.a`).
    if (structure.m_RefStruct) {
      out += " ref";
    }
    if (structure.m_Reflect) {
      out += " reflect";
    }
    if (structure.m_COpaque) {
      out += " opaque";
    }
    if (structure.m_CEnum) {
      out += " cenum";
      for (const auto& member : structure.m_CEnumMembers) {
        out.push_back(' ');
        out += member.m_Name;
        out.push_back('=');
        out += member.m_Value;
      }
    }
    directives(structure.m_Annotations);
    user_annotations(structure.m_UserAnnotations);
    out += " {";
    for (const auto& field : structure.m_Fields) {
      out += field.m_Name;
      out.push_back(':');
      out += field.m_Type.m_Name.Str();
      out += " public=";
      AppendSurfaceBool(out, field.m_PublicSymbol);
      if (field.m_PackageOnly) {
        out += " pkg";  // D1106: importers' field access depends on it
      }
      if (field.m_HasDefault) {
        // RF1.a: the hidden `$default$` constant is private, but an importer
        // copies its folded value, so a changed or removed default must rekey
        // the importers.
        const auto hidden = DefaultConstantName(structure.m_Name, field.m_Name);
        if (module.m_ConstantIndex) {
          if (const auto ci = module.m_ConstantIndex->find(hidden);
              ci != module.m_ConstantIndex->end() &&
              ci->second < module.m_Constants.size()) {
            out += " default ";
            AppendConstantValueText(out, module.m_Constants[ci->second]);
          }
        } else {
          for (const auto& c : module.m_Constants) {
            if (c.m_Name == hidden) {
              out += " default ";
              AppendConstantValueText(out, c);
              break;
            }
          }
        }
      }
      directives(field.m_Annotations);
      user_annotations(field.m_UserAnnotations);
      out.push_back(';');
    }
    out += "}\n";
  }
  for (const auto& c : module.m_Constants) {
    // D-P2.20 (b5 verifier): a conformance's `const X.NAME` (the only dotted
    // constant name) is read by importers through a bound (`T.NAME` in an
    // instance they build) whatever its visibility, so a private one is surface
    // too; ` private` keeps a pub
    // -> private edit rekeying the importers that name `b::X.NAME` directly.
    if (c.m_PublicSymbol || c.m_Name.find('.') != std::string::npos) {
      out += "const ";
      out += c.m_Name;
      out.push_back(':');
      AppendConstantValueText(out, c);
      if (!c.m_PublicSymbol) {
        out += " private";
      }
      out.push_back('\n');
    }
  }
  for (const auto& alias : module.m_Aliases) {
    if (alias.m_PublicSymbol && alias.m_Resolved) {
      // A generic alias spells its parameters: `type V<A,B>=Pair<A, B>` and
      // `type V<B,A>=Pair<A, B>` expand differently (D474).
      out += "type ";
      out += alias.m_Name;
      AppendGenericNames(out, alias.m_Generics);
      out.push_back('=');
      out += alias.m_Resolved->m_Name.Str();
      out.push_back('\n');
    }
  }
  // D-P2.20 (b5 audit): a pub static / `extern C let|var` is read in place by
  // importers: its type (layout, check; size and placement follow from it), the
  // storage an importer's declaration spells (symbol, thread-local,
  // `@layout::align`, `@link::dllimport`) and `var` (writes). Signature-phase
  // fields only: a summary prediction reads this text before the defining
  // unit's bodies run. The initializer image is not here: importers never fold
  // one.
  for (const auto& g : module.m_Globals) {
    if (!g.m_PublicSymbol || (!g.m_IsStatic && !g.m_CExtern)) {
      continue;
    }
    out += g.m_CExtern ? "extern " : "static ";
    out += g.m_Name;
    out.push_back(':');
    out += g.m_Type.m_Name.Str();
    out += " link=";
    out += g.m_LinkName;
    out += " var=";
    AppendSurfaceBool(out, g.m_MutableBinding);
    out += " tls=";
    AppendSurfaceBool(out, g.m_PerThread);
    directives(g.m_Annotations);
    out.push_back('\n');
  }
  // SO.2 (D939): `pub(std)` names refuse importers outside shipped std (E0111).
  for (const auto& [name, written] : module.m_StdOnly) {
    (void)written;
    out += "std_only ";
    out += name;
    out.push_back('\n');
  }
  // D1106: `pub(pkg)` names refuse importers of other packages (E0111).
  for (const auto& [name, written] : module.m_PkgOnly) {
    (void)written;
    out += "pkg_only ";
    out += name;
    out.push_back('\n');
  }
  // R4c c2: an impl elsewhere checks against these (unresolved spellings, Self
  // kept); a module without interfaces / impls keeps its text byte for byte
  // (D567).
  for (const auto& interface : module.m_Interfaces) {
    if (!interface.m_PublicSymbol) {
      continue;
    }
    // D-P2.20 audit: generics with their bounds / defaults, associated type
    // bounds, associated consts and every requirement flag an impl or a caller
    // elsewhere checks.
    if (interface.m_UnsafeInterface) {
      out += "unsafe ";
    }
    out += "interface ";
    out += interface.m_Name;
    AppendGenericNames(out, interface.m_Generics);
    directives(interface.m_Annotations);
    out += " {";
    for (const auto& a : interface.m_Types) {
      out += a.m_Ref ? "ref type " : "type ";  // DF.3b, crux-deep-9
      out += a.m_Name;
      AppendGenericNames(out, a.m_Bound);
      out.push_back(';');
    }
    for (const auto& c : interface.m_Constants) {
      out += "const ";
      out += c.m_Name;
      out.push_back(':');
      out += c.m_Type.m_Name.Str();
      out.push_back(';');
    }
    for (const auto& r : interface.m_Requirements) {
      out += "fn ";
      out += r.m_Name;
      AppendGenericNames(out, r.m_Generics);
      out.push_back('(');
      for (const auto& p : r.m_Parameters) {
        if (p.m_Params) {
          out += "params ";
        }
        out += p.m_Type.m_Name.Str();
        out.push_back(',');
      }
      out += "):";
      out += r.m_Result.m_Name.Str();
      out += " from=";
      out += r.m_BorrowFrom;
      for (const auto& more : r.m_BorrowFromMore) {
        out.push_back(',');
        out += more;
      }
      for (const auto& field : r.m_BorrowFromFields) {
        out.push_back('.');
        out += field;
      }
      out += " unsafe=";
      AppendSurfaceBool(out, r.m_UnsafeFunction);
      out += " never=";
      AppendSurfaceBool(out, r.m_NeverResult);
      out += " async=";
      AppendSurfaceBool(out, r.m_AsyncFunction);
      out += r.m_HasDefaultBody ? "=default;" : ";";
    }
    out += "}\n";
  }
  // IS1 A2: list conformances WITH interface args (`Into<A>` vs `Into<B>`
  // differ) and the module-scope associated types they map through (D475).
  const auto spell = [](const auto& self, std::string& to,
                        const Type& t) -> void {
    to += t.m_Name.Str();
    to.push_back('/');
    AppendSurfaceInt(to, static_cast<int>(t.m_Form));
    if (t.m_Element) {
      to.push_back('[');
      self(self, to, *t.m_Element);
      to.push_back(']');
    }
    if (t.m_Args) {
      to.push_back('<');
      for (const auto& a : *t.m_Args) {
        self(self, to, a.m_Type);
        to.push_back(',');
      }
      to.push_back('>');
    }
  };
  const auto written = [&](std::string& to, const Type& t) {
    spell(spell, to, t);
  };
  for (const auto& c : module.m_Conformances) {
    out += "conform ";
    if (c.m_UnsafeMarker) {
      out += "unsafe ";
    }
    written(out, c.m_InterfaceType);
    out += " for ";
    written(out, c.m_Target);
    // H4.1b: a conditional head decides which instances opt in. Foreign
    // statements resolve a copy of their parameters on the statement record.
    const auto& head =
        c.m_StatementRecord &&
                *c.m_StatementRecord < module.m_StatementRecords.size()
            ? module.m_StatementRecords[*c.m_StatementRecord].m_StatementGenerics
            : c.m_StatementGenerics;
    for (const auto& p : head) {
      out.push_back(' ');
      out += p.m_Name;
      out.push_back(':');
      for (size_t i = 0; i < p.m_Bounds.size(); ++i) {
        out += p.m_Bounds[i];
        if (i < p.m_BoundArgs.size() && p.m_BoundArgs[i]) {
          out.push_back('<');
          for (const auto& argument : *p.m_BoundArgs[i]) {
            written(out, argument.m_Type);
            out.push_back(',');
          }
          out.push_back('>');
        }
        out.push_back('+');
      }
      // Include the canonical operand as well. A private alias can change
      // its target while the exported head keeps its original spelling.
      for (const auto& arguments : p.m_InterfaceArgs) {
        for (const auto& argument : arguments) {
          out.push_back('=');
          written(out, argument);
        }
      }
    }
    if (c.m_Statement) {
      out += " stmt";
      // D475: a generic instance elsewhere maps `T.Name` through a statement's
      // resolved associated types, so a changed one must change the key (IS1
      // A5: was the legacy `impl` line).
      if (c.m_StatementRecord &&
          *c.m_StatementRecord < module.m_StatementRecords.size()) {
        for (const auto& a :
             module.m_StatementRecords[*c.m_StatementRecord].m_Types) {
          out += " type ";
          out += a.m_Name;
          out.push_back('=');
          out += a.m_Resolved ? a.m_Resolved->m_Name.Str() : std::string_view("?");
          out.push_back(';');
        }
      }
    }
    out.push_back('\n');
  }
  for (const auto& d : module.m_AssociatedDefinitions) {
    out += "assoc ";
    out += d.m_Owner.m_Name.Str();
    out.push_back('.');
    if (d.m_Interface) {
      written(out, *d.m_Interface);
      out.push_back('.');
    }
    out += d.m_Name;
    out.push_back('=');
    out += d.m_Resolved ? d.m_Resolved->m_Name.Str() : std::string_view("?");
    out.push_back('\n');
  }
  for (const auto& f : module.m_Functions) {
    // L-7 slice 5 (D1079): every const fn body, private ones too (a pub const
    // fn reaches them, and the interpreter runs them for importers).
    if (f.m_ConstFn && f.m_Body) {
      ConstFnSpeller speller{out, {}};
      out += "const fn ";
      out += f.m_LinkName;
      out.push_back(' ');
      for (const auto& p : f.m_Parameters) {
        speller.Symbol(p.m_Symbol);
      }
      speller.SpellStmt(*f.m_Body);
      out.push_back('\n');
    }
    if (f.m_PublicSymbol) {
      // IS1 A6: a qualified member under its key (its link name changes with
      // it).
      out += "fn ";
      if (f.m_ConformanceQualifier) {
        out += QualifiedMemberName(f);
      } else {
        out += f.m_Name;
      }
      AppendGenericNames(out, f.m_Generics);
      // R5c.1 (D-R5c.11, crux-deep-10): a bound edit (a bounded member's added
      // `T: Eq`) changes which calls an importer may make, so it rekeys the
      // importer.
      for (const auto& g : f.m_Generics) {
        if (g.m_RequiresValue) {
          out += " requires-value(" + g.m_Name + ")";
        }
        for (const auto& b : g.m_Bounds) {
          out.push_back(' ');
          out += g.m_Name;
          out.push_back(':');
          out += b;
        }
      }
      out.push_back('(');
      for (const auto& p : f.m_Parameters) {
        // D-P2.20 audit: a `params` slice packs the caller's trailing
        // arguments.
        if (p.m_Params) {
          out += "params ";
        }
        out += p.m_Type.m_Name.Str();
        out.push_back(',');
      }
      if (f.m_CVariadic) {
        out += "...,";
      }
      // H6.1: the calling convention changes every importer's call sequence.
      out += "):";
      out += f.m_Result.m_Name.Str();
      out += " receiver=";
      AppendSurfaceBool(out, f.m_Receiver);
      out += " abi=";
      AppendSurfaceInt(out, static_cast<int>(f.m_CAbi));
      out += Agni::AbiName(f.m_Abi);
      out += " references=";
      if (f.m_BorrowSource) {
        out += "from:";
        AppendSurfaceInt(out, *f.m_BorrowSource);
        for (const size_t field : f.m_BorrowField) {
          out.push_back('.');
          AppendSurfaceInt(out, field);
        }
        // D-P2.20 audit (R4-14): `from a, b` -- the caller's borrow check
        // unions every listed input's loans.
        if (f.m_BorrowSourcesMore) {
          for (const size_t more : *f.m_BorrowSourcesMore) {
            out.push_back(',');
            AppendSurfaceInt(out, more);
          }
        }
      } else {
        out += "non_escaping";
      }
      if (f.m_BorrowCarried) {
        out += " carried";
      }
      if (f.m_ReceiverViewWritten) {
        out += " rview=";
        for (size_t i = 0; i < f.m_ReceiverViewEntries.size(); ++i) {
          if (i != 0) {
            out.push_back(',');
          }
          out += f.m_ReceiverViewEntries[i];
        }
      }
      out += " replace=";
      for (size_t pi = 0; pi < f.m_Parameters.size(); ++pi) {
        AppendSurfaceBool(out, pi < f.m_ReplacesParameters.size() &&
                                   f.m_ReplacesParameters[pi]);
      }
      // P2 b4: every flag an importer's call check reads (E0830 unsafe, E0851
      // target features, reachability after a `never` call, `await` on an async
      // / gen call): the module summaries predict the importer's check from
      // this surface alone.
      out += " unsafe=";
      AppendSurfaceBool(out, f.m_UnsafeFunction);
      out += " never=";
      AppendSurfaceBool(out, f.m_NeverResult);
      out += " async=";
      AppendSurfaceBool(out, f.m_AsyncFunction);
      if (f.m_AsyncFunction && !TaskPolicy(f).empty()) {
        out += " task=";
        out += TaskPolicy(f);
      }
      out += " const=";
      AppendSurfaceBool(out, f.m_ConstFn);
      out += " features=";
      for (const auto& feature : f.m_TargetFeatures) {
        out += feature;
        out.push_back(',');
      }
      // D-P2.20 audit: an `extern` / `export C fn` is called by its C symbol
      // (`@link::name`), which no other surface field spells.
      if (f.m_CAbi != Function::CAbi::None) {
        out += " link=";
        out += f.m_LinkName;
        directives(f.m_Annotations);
      }
      user_annotations(f.m_UserAnnotations);
      out.push_back('\n');
      // D787 (crux-deep-11): an importer's lowering inlines a projection body,
      // so the body is interface: editing it rekeys every importer.
      if (const auto* body = InlineProjection(f)) {
        out += "inline ";
        out += f.m_LinkName;
        out.push_back(' ');
        out += ProjectionText(f, *body);
        out.push_back('\n');
      }
    }
  }
  return out;
}

}  // namespace Agni
