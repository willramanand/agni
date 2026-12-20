#include "sema/surface/describe.h"

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "language/capabilities.h"
#include "model/annotation.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/interface.h"
#include "model/module.h"
#include "model/program.h"
#include "model/projection.h"
#include "model/qualified_member.h"
#include "model/type.h"
#include "model/unit.h"
#include "sema/surface/DescribeInternal.hpp"
#include "target.hpp"

namespace crux {

SplitInterfaceText DescribeInterface(const Program& program, size_t unit_idx) {
  const Module& module = program.units[unit_idx]->module;
  SplitInterfaceText parts;
  parts.decl.reserve(256 + module.functions.size() * 64 +
                     module.structures.size() * 64);
  parts.layout.reserve(128 + module.structures.size() * 64);
  parts.borrow_export.reserve(128 + module.functions.size() * 32);
  parts.inline_body.reserve(128 + module.functions.size() * 32);

  parts.decl += module.name;
  parts.decl.push_back('\n');

  auto append_directives = [](std::string& dst,
                              const std::vector<BuiltinAnnotation>& list,
                              bool layout_only, bool skip_layout) {
    for (const auto& a : list) {
      const bool is_layout = a.space == "layout";
      if ((layout_only && !is_layout) || (skip_layout && is_layout)) {
        continue;
      }
      dst += " @";
      dst += a.space;
      dst += "::";
      dst += a.name;
      if (a.number) {
        dst.push_back('(');
        AppendSurfaceInt(dst, *a.number);
        dst.push_back(')');
      } else if (a.text) {
        dst += "(\"";
        AppendSurfaceInt(dst, a.text->size());
        dst.push_back(':');
        dst += *a.text;
        dst.push_back('"');
        for (const auto& more : a.more_texts) {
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
      if (!ua.resolved_struct.empty()) {
        dst += " @@";
        dst += ua.resolved_struct;
        dst.push_back('=');
        dst += ua.canonical_value;
      }
    }
  };
  auto append_caps = [&](const Caps& storage, const Type& t,
                         const CapFormulas& formulas, bool is_generic,
                         std::string_view kind_tag, std::string_view nm) {
    parts.layout += kind_tag;
    parts.layout += nm;
    parts.layout += " copyable=";
    AppendSurfaceBool(parts.layout, storage.copyable);
    parts.layout += " cleanup=";
    AppendSurfaceBool(parts.layout, storage.cleanup);
    parts.layout += " plain=";
    AppendSurfaceBool(parts.layout, storage.plain);
    parts.layout += " zero_valid=";
    AppendSurfaceBool(parts.layout, storage.zero_valid);
    parts.layout.push_back('\n');

    parts.decl += " results=";
    AppendSurfaceBool(parts.decl, t.contains_result());

    parts.borrow_export += kind_tag;
    parts.borrow_export += nm;
    parts.borrow_export += " released_linear=";
    AppendSurfaceBool(parts.borrow_export, storage.released_linear);
    parts.borrow_export += " interior=";
    AppendSurfaceBool(parts.borrow_export, storage.interior);
    parts.borrow_export += " borrows=";
    AppendSurfaceBool(parts.borrow_export, storage.borrows);
    parts.borrow_export += " mutable_borrows=";
    AppendSurfaceBool(parts.borrow_export, storage.mutable_borrows);
    parts.borrow_export += " loan_drop=";
    AppendSurfaceBool(parts.borrow_export, storage.loan_drop);
    parts.borrow_export += " share=";
    AppendSurfaceBool(parts.borrow_export, storage.share);
    parts.borrow_export += " transfer=";
    AppendSurfaceBool(parts.borrow_export, storage.transfer);
    parts.borrow_export += " reload_safe=";
    AppendSurfaceBool(parts.borrow_export, storage.reload_safe);
    parts.borrow_export += " strict_promises=";
    AppendSurfaceBool(parts.borrow_export, kStrictCapabilityPromises);
    if (is_generic && formulas.valid) {
      parts.borrow_export += " formulas=";
      parts.borrow_export += formulas.canonical_text();
    }
  };
  auto append_cap_contracts = [&](const auto& decl) {
    if (decl.not_share) {
      parts.borrow_export += " !share";
    }
    if (decl.not_transfer) {
      parts.borrow_export += " !transfer";
    }
    if (decl.not_reload_safe) {
      parts.borrow_export += " !reload_safe";
    }
    if (decl.not_copy) {
      parts.borrow_export += " !copy";
    }
    if (decl.promised_copy) {
      parts.borrow_export += " promised_copy";
      if (!decl.copy_needs.empty()) {
        parts.borrow_export.push_back('[');
        for (const uint8_t need : decl.copy_needs) {
          AppendSurfaceInt(parts.borrow_export, need);
          parts.borrow_export.push_back(',');
        }
        parts.borrow_export.push_back(']');
      }
    }
    if (decl.promised_plain) {
      parts.borrow_export += " promised_plain";
      if (!decl.plain_needs.empty()) {
        parts.borrow_export.push_back('[');
        for (const uint8_t need : decl.plain_needs) {
          AppendSurfaceInt(parts.borrow_export, need);
          parts.borrow_export.push_back(',');
        }
        parts.borrow_export.push_back(']');
      }
    }
    parts.borrow_export.push_back('\n');
  };

  for (const auto& enumeration : module.enumerations) {
    parts.decl += "enum ";
    parts.decl += enumeration.name;
    AppendGenericNames(parts.decl, enumeration.generics);
    parts.decl += " public=";
    AppendSurfaceBool(parts.decl, enumeration.public_symbol);
    append_caps(enumeration.type.caps(), enumeration.type,
                enumeration.cap_formulas, !enumeration.generics.empty(),
                "enum ", enumeration.name);
    append_cap_contracts(enumeration);
    parts.layout += "enum ";
    parts.layout += enumeration.name;
    parts.layout += " drop=";
    AppendSurfaceBool(parts.layout, enumeration.destructor != nullptr);
    append_directives(parts.layout, enumeration.annotations, true, false);
    parts.layout.push_back('\n');
    if (enumeration.linear) {
      parts.decl += " linear";
    }
    if (enumeration.ref_enum) {
      parts.decl += " ref";
    }
    append_directives(parts.decl, enumeration.annotations, false, true);
    append_user_anns(parts.decl, enumeration.user_annotations);
    parts.decl += " {";
    for (const auto& variant : enumeration.variants) {
      parts.decl += variant.name;
      if (variant.inactive) {
        parts.decl += " off";
      }
      append_user_anns(parts.decl, variant.user_annotations);
      parts.decl += variant.wraps ? " wraps{" : "{";
      for (const auto& field : variant.fields) {
        parts.decl += field.name;
        parts.decl.push_back(':');
        parts.decl += field.type.name.str();
        parts.decl += " public=";
        AppendSurfaceBool(parts.decl, field.public_symbol);
        append_user_anns(parts.decl, field.user_annotations);
        parts.decl.push_back(';');
      }
      parts.decl.push_back('}');
    }
    parts.decl += "}\n";
  }
  for (const auto& structure : module.structures) {
    parts.decl += "struct ";
    parts.decl += structure.name;
    AppendGenericNames(parts.decl, structure.generics);
    parts.decl += " public=";
    AppendSurfaceBool(parts.decl, structure.public_symbol);
    append_caps(structure.type.caps(), structure.type, structure.cap_formulas,
                !structure.generics.empty(), "struct ", structure.name);
    append_cap_contracts(structure);
    parts.layout += "struct ";
    parts.layout += structure.name;
    parts.layout += " destructor=";
    AppendSurfaceBool(parts.layout, structure.destructor != nullptr);
    parts.layout += " c=";
    AppendSurfaceBool(parts.layout, structure.c_layout);
    parts.layout += " u=";
    AppendSurfaceBool(parts.layout, structure.c_union);
    append_directives(parts.layout, structure.annotations, true, false);
    if (structure.linear) {
      parts.decl += " linear";
    }
    if (structure.distinct) {
      parts.decl += " distinct";
    }
    if (structure.ref_struct) {
      parts.decl += " ref";
    }
    if (structure.reflect) {
      parts.decl += " reflect";
    }
    if (structure.c_opaque) {
      parts.decl += " opaque";
    }
    if (structure.c_enum) {
      parts.decl += " cenum";
      for (const auto& member : structure.c_enum_members) {
        parts.decl.push_back(' ');
        parts.decl += member.name;
        parts.decl.push_back('=');
        parts.decl += member.value;
      }
    }
    append_directives(parts.decl, structure.annotations, false, true);
    append_user_anns(parts.decl, structure.user_annotations);
    parts.decl += " {";
    for (const auto& field : structure.fields) {
      parts.decl += field.name;
      parts.decl.push_back(':');
      parts.decl += field.type.name.str();
      parts.decl += " public=";
      AppendSurfaceBool(parts.decl, field.public_symbol);
      if (field.package_only) {
        parts.decl += " pkg";
      }
      if (field.has_default) {
        const auto hidden = default_constant_name(structure.name, field.name);
        if (module.constant_index) {
          if (const auto ci = module.constant_index->find(hidden);
              ci != module.constant_index->end() &&
              ci->second < module.constants.size()) {
            parts.decl += " default ";
            AppendConstantValueText(parts.decl, module.constants[ci->second]);
          }
        } else {
          for (const auto& c : module.constants) {
            if (c.name == hidden) {
              parts.decl += " default ";
              AppendConstantValueText(parts.decl, c);
              break;
            }
          }
        }
      }
      append_directives(parts.layout, field.annotations, true, false);
      append_directives(parts.decl, field.annotations, false, true);
      append_user_anns(parts.decl, field.user_annotations);
      parts.decl.push_back(';');
    }
    parts.decl += "}\n";
    parts.layout.push_back('\n');
  }
  for (const auto& c : module.constants) {
    if (c.public_symbol || c.name.find('.') != std::string::npos) {
      parts.decl += "const ";
      parts.decl += c.name;
      parts.decl.push_back(':');
      AppendConstantValueText(parts.decl, c);
      if (!c.public_symbol) {
        parts.decl += " private";
      }
      parts.decl.push_back('\n');
    }
  }
  for (const auto& alias : module.aliases) {
    if (alias.public_symbol && alias.resolved) {
      parts.decl += "type ";
      parts.decl += alias.name;
      AppendGenericNames(parts.decl, alias.generics);
      parts.decl.push_back('=');
      parts.decl += alias.resolved->name.str();
      parts.decl.push_back('\n');
    }
  }
  for (const auto& g : module.globals) {
    if (!g.public_symbol || (!g.is_static && !g.c_extern)) {
      continue;
    }
    parts.decl += g.c_extern ? "extern " : "static ";
    parts.decl += g.name;
    parts.decl.push_back(':');
    parts.decl += g.type.name.str();
    parts.decl += " link=";
    parts.decl += g.link_name;
    parts.decl += " var=";
    AppendSurfaceBool(parts.decl, g.mutable_binding);
    parts.decl += " tls=";
    AppendSurfaceBool(parts.decl, g.per_thread);
    append_directives(parts.decl, g.annotations, false, true);
    append_directives(parts.layout, g.annotations, true, false);
    parts.decl.push_back('\n');
  }
  for (const auto& [name, written] : module.std_only) {
    (void)written;
    parts.decl += "std_only ";
    parts.decl += name;
    parts.decl.push_back('\n');
  }
  for (const auto& [name, written] : module.pkg_only) {
    (void)written;
    parts.decl += "pkg_only ";
    parts.decl += name;
    parts.decl.push_back('\n');
  }
  for (const auto& interface : module.interfaces) {
    if (!interface.public_symbol) {
      continue;
    }
    if (interface.unsafe_interface) {
      parts.decl += "unsafe ";
    }
    parts.decl += "interface ";
    parts.decl += interface.name;
    AppendGenericNames(parts.decl, interface.generics);
    append_directives(parts.decl, interface.annotations, false, false);
    parts.decl += " {";
    for (const auto& a : interface.types) {
      parts.decl += a.ref ? "ref type " : "type ";
      parts.decl += a.name;
      AppendGenericNames(parts.decl, a.bound);
      parts.decl.push_back(';');
    }
    for (const auto& c : interface.constants) {
      parts.decl += "const ";
      parts.decl += c.name;
      parts.decl.push_back(':');
      parts.decl += c.type.name.str();
      parts.decl.push_back(';');
    }
    for (const auto& r : interface.requirements) {
      parts.decl += "fn ";
      parts.decl += r.name;
      AppendGenericNames(parts.decl, r.generics);
      parts.decl.push_back('(');
      for (const auto& p : r.parameters) {
        if (p.params) {
          parts.decl += "params ";
        }
        parts.decl += p.type.name.str();
        parts.decl.push_back(',');
      }
      parts.decl += "):";
      parts.decl += r.result.name.str();
      parts.decl += " from=";
      parts.decl += r.borrow_from;
      for (const auto& more : r.borrow_from_more) {
        parts.decl.push_back(',');
        parts.decl += more;
      }
      for (const auto& field : r.borrow_from_fields) {
        parts.decl.push_back('.');
        parts.decl += field;
      }
      parts.decl += " unsafe=";
      AppendSurfaceBool(parts.decl, r.unsafe_function);
      parts.decl += " never=";
      AppendSurfaceBool(parts.decl, r.never_result);
      parts.decl += " async=";
      AppendSurfaceBool(parts.decl, r.async_function);
      parts.decl += r.has_default_body ? "=default;" : ";";
    }
    parts.decl += "}\n";
  }
  const auto spell = [](const auto& self, std::string& to,
                        const Type& t) -> void {
    to += t.name.str();
    to.push_back('/');
    AppendSurfaceInt(to, static_cast<int>(t.form));
    if (t.element) {
      to.push_back('[');
      self(self, to, *t.element);
      to.push_back(']');
    }
    if (t.args) {
      to.push_back('<');
      for (const auto& a : *t.args) {
        self(self, to, a.type);
        to.push_back(',');
      }
      to.push_back('>');
    }
  };
  const auto written = [&](std::string& to, const Type& t) {
    spell(spell, to, t);
  };
  for (const auto& c : module.conformances) {
    parts.decl += "conform ";
    if (c.unsafe_marker) {
      parts.decl += "unsafe ";
    }
    written(parts.decl, c.interface_type);
    parts.decl += " for ";
    written(parts.decl, c.target);
    const auto& head =
        c.statement_record &&
                *c.statement_record < module.statement_records.size()
            ? module.statement_records[*c.statement_record].statement_generics
            : c.statement_generics;
    for (const auto& p : head) {
      parts.decl.push_back(' ');
      parts.decl += p.name;
      parts.decl.push_back(':');
      for (size_t i = 0; i < p.bounds.size(); ++i) {
        parts.decl += p.bounds[i];
        if (i < p.bound_args.size() && p.bound_args[i]) {
          parts.decl.push_back('<');
          for (const auto& argument : *p.bound_args[i]) {
            written(parts.decl, argument.type);
            parts.decl.push_back(',');
          }
          parts.decl.push_back('>');
        }
        parts.decl.push_back('+');
      }
      for (const auto& arguments : p.interface_args) {
        for (const auto& argument : arguments) {
          parts.decl.push_back('=');
          written(parts.decl, argument);
        }
      }
    }
    if (c.statement) {
      parts.decl += " stmt";
      if (c.statement_record &&
          *c.statement_record < module.statement_records.size()) {
        for (const auto& a :
             module.statement_records[*c.statement_record].types) {
          parts.decl += " type ";
          parts.decl += a.name;
          parts.decl.push_back('=');
          parts.decl +=
              a.resolved ? a.resolved->name.str() : std::string_view("?");
          parts.decl.push_back(';');
        }
      }
    }
    parts.decl.push_back('\n');
  }
  for (const auto& d : module.associated_definitions) {
    parts.decl += "assoc ";
    parts.decl += d.owner.name.str();
    parts.decl.push_back('.');
    if (d.interface) {
      written(parts.decl, *d.interface);
      parts.decl.push_back('.');
    }
    parts.decl += d.name;
    parts.decl.push_back('=');
    parts.decl += d.resolved ? d.resolved->name.str() : std::string_view("?");
    parts.decl.push_back('\n');
  }
  for (const auto& f : module.functions) {
    if (f.const_fn && f.body) {
      ConstFnSpeller speller{parts.inline_body, {}};
      parts.inline_body += "const fn ";
      parts.inline_body += f.link_name;
      parts.inline_body.push_back(' ');
      for (const auto& p : f.parameters) {
        speller.Symbol(p.symbol);
      }
      speller.SpellStmt(*f.body);
      parts.inline_body.push_back('\n');
    } else if (f.public_symbol && f.body &&
               (f.inline_hint == "inline" || !f.generics.empty() ||
                f.owner_generics != 0)) {
      ConstFnSpeller speller{parts.inline_body, {}};
      parts.inline_body += "inline_body ";
      parts.inline_body += f.link_name;
      parts.inline_body.push_back(' ');
      parts.inline_body += f.inline_hint;
      for (const auto& p : f.parameters) {
        speller.Symbol(p.symbol);
      }
      speller.SpellStmt(*f.body);
      parts.inline_body.push_back('\n');
    }
    if (f.public_symbol) {
      parts.decl += "fn ";
      if (f.conformance_qualifier) {
        parts.decl += qualified_member_name(f);
      } else {
        parts.decl += f.name;
      }
      AppendGenericNames(parts.decl, f.generics);
      for (const auto& g : f.generics) {
        if (g.requires_value) {
          parts.decl += " requires-value(" + g.name + ")";
        }
        for (const auto& b : g.bounds) {
          parts.decl.push_back(' ');
          parts.decl += g.name;
          parts.decl.push_back(':');
          parts.decl += b;
        }
      }
      parts.decl.push_back('(');
      for (const auto& p : f.parameters) {
        if (p.params) {
          parts.decl += "params ";
        }
        parts.decl += p.type.name.str();
        parts.decl.push_back(',');
      }
      if (f.c_variadic) {
        parts.decl += "...,";
      }
      parts.decl += "):";
      parts.decl += f.result.name.str();
      parts.decl += " receiver=";
      AppendSurfaceBool(parts.decl, f.receiver);
      parts.decl += " abi=";
      AppendSurfaceInt(parts.decl, static_cast<int>(f.c_abi));
      parts.decl += Agni::AbiName(f.abi);
      parts.decl += " references=";
      if (f.borrow_source) {
        parts.decl += "from:";
        AppendSurfaceInt(parts.decl, *f.borrow_source);
        for (const size_t field : f.borrow_field) {
          parts.decl.push_back('.');
          AppendSurfaceInt(parts.decl, field);
        }
        if (f.borrow_sources_more) {
          for (const size_t more : *f.borrow_sources_more) {
            parts.decl.push_back(',');
            AppendSurfaceInt(parts.decl, more);
          }
        }
      } else {
        parts.decl += "non_escaping";
      }
      parts.decl += " unsafe=";
      AppendSurfaceBool(parts.decl, f.unsafe_function);
      parts.decl += " never=";
      AppendSurfaceBool(parts.decl, f.never_result);
      parts.decl += " async=";
      AppendSurfaceBool(parts.decl, f.async_function);
      if (f.async_function && !TaskPolicy(f).empty()) {
        parts.decl += " task=";
        parts.decl += TaskPolicy(f);
      }
      parts.decl += " const=";
      AppendSurfaceBool(parts.decl, f.const_fn);
      parts.decl += " features=";
      for (const auto& feature : f.target_features) {
        parts.decl += feature;
        parts.decl.push_back(',');
      }
      if (f.c_abi != Function::CAbi::None) {
        parts.decl += " link=";
        parts.decl += f.link_name;
        append_directives(parts.decl, f.annotations, false, true);
      }
      append_user_anns(parts.decl, f.user_annotations);
      parts.decl.push_back('\n');

      parts.borrow_export += "fn ";
      parts.borrow_export += f.link_name;
      if (f.borrow_carried) {
        parts.borrow_export += " carried";
      }
      if (f.receiver_view_written) {
        parts.borrow_export += " rview=";
        for (size_t i = 0; i < f.receiver_view_entries.size(); ++i) {
          if (i != 0) {
            parts.borrow_export.push_back(',');
          }
          parts.borrow_export += f.receiver_view_entries[i];
        }
      }
      parts.borrow_export += " replace=";
      for (size_t pi = 0; pi < f.parameters.size(); ++pi) {
        AppendSurfaceBool(parts.borrow_export, pi < f.replaces_parameters.size() &&
                                                   f.replaces_parameters[pi]);
      }
      parts.borrow_export.push_back('\n');

      if (const auto* proj = inline_projection(f)) {
        parts.inline_body += "inline ";
        parts.inline_body += f.link_name;
        parts.inline_body.push_back(' ');
        parts.inline_body += projection_text(f, *proj);
        parts.inline_body.push_back('\n');
      }
    }
  }
  parts.decl += "reexports\n";
  const auto reexports = imported_symbol_identities(program, unit_idx, true);
  if (!reexports) {
    std::fputs("internal error: invalid import index in surface description\n",
               stderr);
    std::fflush(stderr);
    std::abort();
  }
  parts.decl += *reexports;
  return parts;
}

}  // namespace crux
