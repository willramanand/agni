#include "sema/surface/Describe.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

#include "language/Capabilities.hpp"
#include "model/Annotation.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Interface.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Projection.hpp"
#include "model/QualifiedMember.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/surface/DescribeInternal.hpp"
#include "target.hpp"

namespace Agni {

std::expected<SplitInterfaceText, std::string> DescribeInterface(
    const Program& program, size_t unit_idx) {
  const Module& module = program.m_Units[unit_idx]->m_Module;
  SplitInterfaceText parts;
  parts.decl.reserve(256 + module.m_Functions.size() * 64 +
                     module.m_Structures.size() * 64);
  parts.layout.reserve(128 + module.m_Structures.size() * 64);
  parts.borrow_export.reserve(128 + module.m_Functions.size() * 32);
  parts.inline_body.reserve(128 + module.m_Functions.size() * 32);

  parts.decl += module.m_Name;
  parts.decl.push_back('\n');

  auto append_directives = [](std::string& dst,
                              const std::vector<BuiltinAnnotation>& list,
                              bool layout_only, bool skip_layout) {
    for (const auto& a : list) {
      const bool is_layout = a.m_Space == "layout";
      if ((layout_only && !is_layout) || (skip_layout && is_layout)) {
        continue;
      }
      dst += " @";
      dst += a.m_Space;
      dst += "::";
      dst += a.m_Name;
      if (a.m_Number) {
        dst.push_back('(');
        AppendSurfaceInt(dst, *a.m_Number);
        dst.push_back(')');
      } else if (a.m_Text) {
        dst += "(\"";
        AppendSurfaceInt(dst, a.m_Text->size());
        dst.push_back(':');
        dst += *a.m_Text;
        dst.push_back('"');
        for (const auto& more : a.m_MoreTexts) {
          dst += ",\"";
          AppendSurfaceInt(dst, more.size());
          dst.push_back(':');
          dst += more;
          dst.push_back('"');
        }
        dst.push_back(')');
      }
    }
  };
  auto append_user_anns = [](std::string& dst,
                             const std::vector<UserAnnotation>& list) {
    for (const auto& ua : list) {
      if (!ua.m_ResolvedStruct.empty()) {
        dst += " @@";
        dst += ua.m_ResolvedStruct;
        dst.push_back('=');
        dst += ua.m_CanonicalValue;
      }
    }
  };
  auto append_caps = [&](const Caps& storage, const Type& t,
                         const CapFormulas& formulas, bool is_generic,
                         std::string_view kind_tag, std::string_view nm) {
    parts.layout += kind_tag;
    parts.layout += nm;
    parts.layout += " copyable=";
    AppendSurfaceBool(parts.layout, storage.m_Copyable);
    parts.layout += " cleanup=";
    AppendSurfaceBool(parts.layout, storage.m_Cleanup);
    parts.layout += " plain=";
    AppendSurfaceBool(parts.layout, storage.m_Plain);
    parts.layout += " zero_valid=";
    AppendSurfaceBool(parts.layout, storage.m_ZeroValid);
    parts.layout.push_back('\n');

    parts.decl += " results=";
    AppendSurfaceBool(parts.decl, t.ContainsResult());

    parts.borrow_export += kind_tag;
    parts.borrow_export += nm;
    parts.borrow_export += " released_linear=";
    AppendSurfaceBool(parts.borrow_export, storage.m_ReleasedLinear);
    parts.borrow_export += " interior=";
    AppendSurfaceBool(parts.borrow_export, storage.m_Interior);
    parts.borrow_export += " borrows=";
    AppendSurfaceBool(parts.borrow_export, storage.m_Borrows);
    parts.borrow_export += " mutable_borrows=";
    AppendSurfaceBool(parts.borrow_export, storage.m_MutableBorrows);
    parts.borrow_export += " loan_drop=";
    AppendSurfaceBool(parts.borrow_export, storage.m_LoanDrop);
    parts.borrow_export += " share=";
    AppendSurfaceBool(parts.borrow_export, storage.m_Share);
    parts.borrow_export += " transfer=";
    AppendSurfaceBool(parts.borrow_export, storage.m_Transfer);
    parts.borrow_export += " reload_safe=";
    AppendSurfaceBool(parts.borrow_export, storage.m_ReloadSafe);
    parts.borrow_export += " strict_promises=";
    AppendSurfaceBool(parts.borrow_export, k_StrictCapabilityPromises);
    if (is_generic && formulas.m_Valid) {
      parts.borrow_export += " formulas=";
      parts.borrow_export += formulas.CanonicalText();
    }
  };
  auto append_cap_contracts = [&](const auto& decl) {
    if (decl.m_NotShare) {
      parts.borrow_export += " !share";
    }
    if (decl.m_NotTransfer) {
      parts.borrow_export += " !transfer";
    }
    if (decl.m_NotReloadSafe) {
      parts.borrow_export += " !reload_safe";
    }
    if (decl.m_NotCopy) {
      parts.borrow_export += " !copy";
    }
    if (decl.m_PromisedCopy) {
      parts.borrow_export += " promised_copy";
      if (!decl.m_CopyNeeds.empty()) {
        parts.borrow_export.push_back('[');
        for (const uint8_t need : decl.m_CopyNeeds) {
          AppendSurfaceInt(parts.borrow_export, need);
          parts.borrow_export.push_back(',');
        }
        parts.borrow_export.push_back(']');
      }
    }
    if (decl.m_PromisedPlain) {
      parts.borrow_export += " promised_plain";
      if (!decl.m_PlainNeeds.empty()) {
        parts.borrow_export.push_back('[');
        for (const uint8_t need : decl.m_PlainNeeds) {
          AppendSurfaceInt(parts.borrow_export, need);
          parts.borrow_export.push_back(',');
        }
        parts.borrow_export.push_back(']');
      }
    }
    parts.borrow_export.push_back('\n');
  };

  for (const auto& enumeration : module.m_Enumerations) {
    parts.decl += "enum ";
    parts.decl += enumeration.m_Name;
    AppendGenericNames(parts.decl, enumeration.m_Generics);
    parts.decl += " public=";
    AppendSurfaceBool(parts.decl, enumeration.m_PublicSymbol);
    append_caps(enumeration.m_Type.Caps(), enumeration.m_Type,
                enumeration.m_CapFormulas, !enumeration.m_Generics.empty(),
                "enum ", enumeration.m_Name);
    append_cap_contracts(enumeration);
    parts.layout += "enum ";
    parts.layout += enumeration.m_Name;
    parts.layout += " drop=";
    AppendSurfaceBool(parts.layout, enumeration.m_Destructor != nullptr);
    append_directives(parts.layout, enumeration.m_Annotations, true, false);
    parts.layout.push_back('\n');
    if (enumeration.m_Linear) {
      parts.decl += " linear";
    }
    if (enumeration.m_RefEnum) {
      parts.decl += " ref";
    }
    append_directives(parts.decl, enumeration.m_Annotations, false, true);
    append_user_anns(parts.decl, enumeration.m_UserAnnotations);
    parts.decl += " {";
    for (const auto& variant : enumeration.m_Variants) {
      parts.decl += variant.m_Name;
      if (variant.m_Inactive) {
        parts.decl += " off";
      }
      append_user_anns(parts.decl, variant.m_UserAnnotations);
      parts.decl += variant.m_Wraps ? " wraps{" : "{";
      for (const auto& field : variant.m_Fields) {
        parts.decl += field.m_Name;
        parts.decl.push_back(':');
        parts.decl += field.m_Type.m_Name.Str();
        parts.decl += " public=";
        AppendSurfaceBool(parts.decl, field.m_PublicSymbol);
        append_user_anns(parts.decl, field.m_UserAnnotations);
        parts.decl.push_back(';');
      }
      parts.decl.push_back('}');
    }
    parts.decl += "}\n";
  }
  for (const auto& structure : module.m_Structures) {
    parts.decl += "struct ";
    parts.decl += structure.m_Name;
    AppendGenericNames(parts.decl, structure.m_Generics);
    parts.decl += " public=";
    AppendSurfaceBool(parts.decl, structure.m_PublicSymbol);
    append_caps(structure.m_Type.Caps(), structure.m_Type, structure.m_CapFormulas,
                !structure.m_Generics.empty(), "struct ", structure.m_Name);
    append_cap_contracts(structure);
    parts.layout += "struct ";
    parts.layout += structure.m_Name;
    parts.layout += " destructor=";
    AppendSurfaceBool(parts.layout, structure.m_Destructor != nullptr);
    parts.layout += " c=";
    AppendSurfaceBool(parts.layout, structure.m_CLayout);
    parts.layout += " u=";
    AppendSurfaceBool(parts.layout, structure.m_CUnion);
    append_directives(parts.layout, structure.m_Annotations, true, false);
    if (structure.m_Linear) {
      parts.decl += " linear";
    }
    if (structure.m_Distinct) {
      parts.decl += " distinct";
    }
    if (structure.m_RefStruct) {
      parts.decl += " ref";
    }
    if (structure.m_Reflect) {
      parts.decl += " reflect";
    }
    if (structure.m_COpaque) {
      parts.decl += " opaque";
    }
    if (structure.m_CEnum) {
      parts.decl += " cenum";
      for (const auto& member : structure.m_CEnumMembers) {
        parts.decl.push_back(' ');
        parts.decl += member.m_Name;
        parts.decl.push_back('=');
        parts.decl += member.m_Value;
      }
    }
    append_directives(parts.decl, structure.m_Annotations, false, true);
    append_user_anns(parts.decl, structure.m_UserAnnotations);
    parts.decl += " {";
    for (const auto& field : structure.m_Fields) {
      parts.decl += field.m_Name;
      parts.decl.push_back(':');
      parts.decl += field.m_Type.m_Name.Str();
      parts.decl += " public=";
      AppendSurfaceBool(parts.decl, field.m_PublicSymbol);
      if (field.m_PackageOnly) {
        parts.decl += " pkg";
      }
      if (field.m_HasDefault) {
        const auto hidden = DefaultConstantName(structure.m_Name, field.m_Name);
        if (module.m_ConstantIndex) {
          if (const auto ci = module.m_ConstantIndex->find(hidden);
              ci != module.m_ConstantIndex->end() &&
              ci->second < module.m_Constants.size()) {
            parts.decl += " default ";
            AppendConstantValueText(parts.decl, module.m_Constants[ci->second]);
          }
        } else {
          for (const auto& c : module.m_Constants) {
            if (c.m_Name == hidden) {
              parts.decl += " default ";
              AppendConstantValueText(parts.decl, c);
              break;
            }
          }
        }
      }
      append_directives(parts.layout, field.m_Annotations, true, false);
      append_directives(parts.decl, field.m_Annotations, false, true);
      append_user_anns(parts.decl, field.m_UserAnnotations);
      parts.decl.push_back(';');
    }
    parts.decl += "}\n";
    parts.layout.push_back('\n');
  }
  for (const auto& c : module.m_Constants) {
    if (c.m_PublicSymbol || c.m_Name.find('.') != std::string::npos) {
      parts.decl += "const ";
      parts.decl += c.m_Name;
      parts.decl.push_back(':');
      AppendConstantValueText(parts.decl, c);
      if (!c.m_PublicSymbol) {
        parts.decl += " private";
      }
      parts.decl.push_back('\n');
    }
  }
  for (const auto& alias : module.m_Aliases) {
    if (alias.m_PublicSymbol && alias.m_Resolved) {
      parts.decl += "type ";
      parts.decl += alias.m_Name;
      AppendGenericNames(parts.decl, alias.m_Generics);
      parts.decl.push_back('=');
      parts.decl += alias.m_Resolved->m_Name.Str();
      parts.decl.push_back('\n');
    }
  }
  for (const auto& g : module.m_Globals) {
    if (!g.m_PublicSymbol || (!g.m_IsStatic && !g.m_CExtern)) {
      continue;
    }
    parts.decl += g.m_CExtern ? "extern " : "static ";
    parts.decl += g.m_Name;
    parts.decl.push_back(':');
    parts.decl += g.m_Type.m_Name.Str();
    parts.decl += " link=";
    parts.decl += g.m_LinkName;
    parts.decl += " var=";
    AppendSurfaceBool(parts.decl, g.m_MutableBinding);
    parts.decl += " tls=";
    AppendSurfaceBool(parts.decl, g.m_PerThread);
    append_directives(parts.decl, g.m_Annotations, false, true);
    append_directives(parts.layout, g.m_Annotations, true, false);
    parts.decl.push_back('\n');
  }
  for (const auto& [name, written] : module.m_StdOnly) {
    (void)written;
    parts.decl += "std_only ";
    parts.decl += name;
    parts.decl.push_back('\n');
  }
  for (const auto& [name, written] : module.m_PkgOnly) {
    (void)written;
    parts.decl += "pkg_only ";
    parts.decl += name;
    parts.decl.push_back('\n');
  }
  for (const auto& interface : module.m_Interfaces) {
    if (!interface.m_PublicSymbol) {
      continue;
    }
    if (interface.m_UnsafeInterface) {
      parts.decl += "unsafe ";
    }
    parts.decl += "interface ";
    parts.decl += interface.m_Name;
    AppendGenericNames(parts.decl, interface.m_Generics);
    append_directives(parts.decl, interface.m_Annotations, false, false);
    parts.decl += " {";
    for (const auto& a : interface.m_Types) {
      parts.decl += a.m_Ref ? "ref type " : "type ";
      parts.decl += a.m_Name;
      AppendGenericNames(parts.decl, a.m_Bound);
      parts.decl.push_back(';');
    }
    for (const auto& c : interface.m_Constants) {
      parts.decl += "const ";
      parts.decl += c.m_Name;
      parts.decl.push_back(':');
      parts.decl += c.m_Type.m_Name.Str();
      parts.decl.push_back(';');
    }
    for (const auto& r : interface.m_Requirements) {
      parts.decl += "fn ";
      parts.decl += r.m_Name;
      AppendGenericNames(parts.decl, r.m_Generics);
      parts.decl.push_back('(');
      for (const auto& p : r.m_Parameters) {
        if (p.m_Params) {
          parts.decl += "params ";
        }
        parts.decl += p.m_Type.m_Name.Str();
        parts.decl.push_back(',');
      }
      parts.decl += "):";
      parts.decl += r.m_Result.m_Name.Str();
      parts.decl += " from=";
      parts.decl += r.m_BorrowFrom;
      for (const auto& more : r.m_BorrowFromMore) {
        parts.decl.push_back(',');
        parts.decl += more;
      }
      for (const auto& field : r.m_BorrowFromFields) {
        parts.decl.push_back('.');
        parts.decl += field;
      }
      parts.decl += " unsafe=";
      AppendSurfaceBool(parts.decl, r.m_UnsafeFunction);
      parts.decl += " never=";
      AppendSurfaceBool(parts.decl, r.m_NeverResult);
      parts.decl += " async=";
      AppendSurfaceBool(parts.decl, r.m_AsyncFunction);
      parts.decl += r.m_HasDefaultBody ? "=default;" : ";";
    }
    parts.decl += "}\n";
  }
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
    parts.decl += "conform ";
    if (c.m_UnsafeMarker) {
      parts.decl += "unsafe ";
    }
    written(parts.decl, c.m_InterfaceType);
    parts.decl += " for ";
    written(parts.decl, c.m_Target);
    const auto& head =
        c.m_StatementRecord &&
                *c.m_StatementRecord < module.m_StatementRecords.size()
            ? module.m_StatementRecords[*c.m_StatementRecord].m_StatementGenerics
            : c.m_StatementGenerics;
    for (const auto& p : head) {
      parts.decl.push_back(' ');
      parts.decl += p.m_Name;
      parts.decl.push_back(':');
      for (size_t i = 0; i < p.m_Bounds.size(); ++i) {
        parts.decl += p.m_Bounds[i];
        if (i < p.m_BoundArgs.size() && p.m_BoundArgs[i]) {
          parts.decl.push_back('<');
          for (const auto& argument : *p.m_BoundArgs[i]) {
            written(parts.decl, argument.m_Type);
            parts.decl.push_back(',');
          }
          parts.decl.push_back('>');
        }
        parts.decl.push_back('+');
      }
      for (const auto& arguments : p.m_InterfaceArgs) {
        for (const auto& argument : arguments) {
          parts.decl.push_back('=');
          written(parts.decl, argument);
        }
      }
    }
    if (c.m_Statement) {
      parts.decl += " stmt";
      if (c.m_StatementRecord &&
          *c.m_StatementRecord < module.m_StatementRecords.size()) {
        for (const auto& a :
             module.m_StatementRecords[*c.m_StatementRecord].m_Types) {
          parts.decl += " type ";
          parts.decl += a.m_Name;
          parts.decl.push_back('=');
          parts.decl +=
              a.m_Resolved ? a.m_Resolved->m_Name.Str() : std::string_view("?");
          parts.decl.push_back(';');
        }
      }
    }
    parts.decl.push_back('\n');
  }
  for (const auto& d : module.m_AssociatedDefinitions) {
    parts.decl += "assoc ";
    parts.decl += d.m_Owner.m_Name.Str();
    parts.decl.push_back('.');
    if (d.m_Interface) {
      written(parts.decl, *d.m_Interface);
      parts.decl.push_back('.');
    }
    parts.decl += d.m_Name;
    parts.decl.push_back('=');
    parts.decl += d.m_Resolved ? d.m_Resolved->m_Name.Str() : std::string_view("?");
    parts.decl.push_back('\n');
  }
  for (const auto& f : module.m_Functions) {
    if (f.m_ConstFn && f.m_Body) {
      ConstFnSpeller speller{parts.inline_body, {}};
      parts.inline_body += "const fn ";
      parts.inline_body += f.m_LinkName;
      parts.inline_body.push_back(' ');
      for (const auto& p : f.m_Parameters) {
        speller.Symbol(p.m_Symbol);
      }
      speller.SpellStmt(*f.m_Body);
      parts.inline_body.push_back('\n');
    } else if (f.m_PublicSymbol && f.m_Body &&
               (f.m_InlineHint == "inline" || !f.m_Generics.empty() ||
                f.m_OwnerGenerics != 0)) {
      ConstFnSpeller speller{parts.inline_body, {}};
      parts.inline_body += "inline_body ";
      parts.inline_body += f.m_LinkName;
      parts.inline_body.push_back(' ');
      parts.inline_body += f.m_InlineHint;
      for (const auto& p : f.m_Parameters) {
        speller.Symbol(p.m_Symbol);
      }
      speller.SpellStmt(*f.m_Body);
      parts.inline_body.push_back('\n');
    }
    if (f.m_PublicSymbol) {
      parts.decl += "fn ";
      if (f.m_ConformanceQualifier) {
        parts.decl += QualifiedMemberName(f);
      } else {
        parts.decl += f.m_Name;
      }
      AppendGenericNames(parts.decl, f.m_Generics);
      for (const auto& g : f.m_Generics) {
        if (g.m_RequiresValue) {
          parts.decl += " requires-value(" + g.m_Name + ")";
        }
        for (const auto& b : g.m_Bounds) {
          parts.decl.push_back(' ');
          parts.decl += g.m_Name;
          parts.decl.push_back(':');
          parts.decl += b;
        }
      }
      parts.decl.push_back('(');
      for (const auto& p : f.m_Parameters) {
        if (p.m_Params) {
          parts.decl += "params ";
        }
        parts.decl += p.m_Type.m_Name.Str();
        parts.decl.push_back(',');
      }
      if (f.m_CVariadic) {
        parts.decl += "...,";
      }
      parts.decl += "):";
      parts.decl += f.m_Result.m_Name.Str();
      parts.decl += " receiver=";
      AppendSurfaceBool(parts.decl, f.m_Receiver);
      parts.decl += " abi=";
      AppendSurfaceInt(parts.decl, static_cast<int>(f.m_CAbi));
      parts.decl += Agni::AbiName(f.m_Abi);
      parts.decl += " references=";
      if (f.m_BorrowSource) {
        parts.decl += "from:";
        AppendSurfaceInt(parts.decl, *f.m_BorrowSource);
        for (const size_t field : f.m_BorrowField) {
          parts.decl.push_back('.');
          AppendSurfaceInt(parts.decl, field);
        }
        if (f.m_BorrowSourcesMore) {
          for (const size_t more : *f.m_BorrowSourcesMore) {
            parts.decl.push_back(',');
            AppendSurfaceInt(parts.decl, more);
          }
        }
      } else {
        parts.decl += "non_escaping";
      }
      parts.decl += " unsafe=";
      AppendSurfaceBool(parts.decl, f.m_UnsafeFunction);
      parts.decl += " never=";
      AppendSurfaceBool(parts.decl, f.m_NeverResult);
      parts.decl += " async=";
      AppendSurfaceBool(parts.decl, f.m_AsyncFunction);
      if (f.m_AsyncFunction && !TaskPolicy(f).empty()) {
        parts.decl += " task=";
        parts.decl += TaskPolicy(f);
      }
      parts.decl += " const=";
      AppendSurfaceBool(parts.decl, f.m_ConstFn);
      parts.decl += " features=";
      for (const auto& feature : f.m_TargetFeatures) {
        parts.decl += feature;
        parts.decl.push_back(',');
      }
      if (f.m_CAbi != Function::CAbi::None) {
        parts.decl += " link=";
        parts.decl += f.m_LinkName;
        append_directives(parts.decl, f.m_Annotations, false, true);
      }
      append_user_anns(parts.decl, f.m_UserAnnotations);
      parts.decl.push_back('\n');

      parts.borrow_export += "fn ";
      parts.borrow_export += f.m_LinkName;
      if (f.m_BorrowCarried) {
        parts.borrow_export += " carried";
      }
      if (f.m_ReceiverViewWritten) {
        parts.borrow_export += " rview=";
        for (size_t i = 0; i < f.m_ReceiverViewEntries.size(); ++i) {
          if (i != 0) {
            parts.borrow_export.push_back(',');
          }
          parts.borrow_export += f.m_ReceiverViewEntries[i];
        }
      }
      parts.borrow_export += " replace=";
      for (size_t pi = 0; pi < f.m_Parameters.size(); ++pi) {
        AppendSurfaceBool(parts.borrow_export, pi < f.m_ReplacesParameters.size() &&
                                                   f.m_ReplacesParameters[pi]);
      }
      parts.borrow_export.push_back('\n');

      if (const auto* proj = InlineProjection(f)) {
        parts.inline_body += "inline ";
        parts.inline_body += f.m_LinkName;
        parts.inline_body.push_back(' ');
        parts.inline_body += ProjectionText(f, *proj);
        parts.inline_body.push_back('\n');
      }
    }
  }
  parts.decl += "reexports\n";
  const auto reexports = ImportedSymbolIdentities(program, unit_idx, true);
  if (!reexports) {
    return std::unexpected(reexports.error());
  }
  parts.decl += *reexports;
  return parts;
}

}  // namespace Agni
