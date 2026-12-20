#include "sema/surface/describe.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <vector>

#include "capability_graph.hpp"
#include "language/capabilities.h"
#include "model/annotation.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/display.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/interface.h"
#include "model/module.h"
#include "model/program.h"
#include "model/projection.h"
#include "model/qualified_member.h"
#include "model/type.h"
#include "model/unit.h"
#include "model/wide_constant.h"
#include "support/fingerprint.h"
#include "target.hpp"

namespace crux {

namespace {
template <typename Int>
inline void AppendInt(std::string& out, Int v) {
  char buf[32];
  const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), v);
  if (ec == std::errc{}) {
    out.append(buf, static_cast<size_t>(ptr - buf));
  }
}
inline void AppendBool(std::string& out, bool b) {
  out.push_back(b ? '1' : '0');
}
void AppendGenericNames(std::string& out,
                        const std::vector<GenericParam>& generics) {
  if (generics.empty()) {
    return;
  }
  for (size_t gi = 0; gi < generics.size(); ++gi) {
    const auto& g = generics[gi];
    // DF.3a: the `linear` / `ref` prefixes change which instances exist
    // (crux-deep-9).
    out.push_back(gi == 0 ? '<' : ',');
    if (g.linear) {
      out += "linear ";
    }
    if (g.ref) {
      out += "ref ";
    }
    if (g.const_type) {
      out += "const ";
    }
    out += g.name;
    // D-P2.20 audit: everything an importer's check of `S<X>` / `f<X>` / `I<X>`
    // reads: a const param's type, the bounds (with written interface args and
    // `Fn(A): R` signatures) and an interface param's default.
    if (g.const_type) {
      out.push_back(':');
      out += g.const_type->name.str();
    }
    for (size_t i = 0; i < g.bounds.size(); ++i) {
      out.push_back(i ? '+' : ':');
      out += g.bounds[i];
      if (i < g.bound_args.size() && g.bound_args[i]) {
        out.push_back('[');
        for (const auto& a : *g.bound_args[i]) {
          out += a.type.name.str();
          out.push_back(';');
        }
        out.push_back(']');
      }
    }
    if (g.fn_bound) {
      out += " fn";
      if (g.fn_bound_mutable) {
        out += "mut";
      }
      if (g.fn_bound_once) {
        out += "once";
      }
      if (g.fn_bound_lending) {
        out += "+lending";
      }
      out.push_back('=');
      out += g.fn_bound->name.str();
    }
    if (g.default_type) {
      out.push_back('=');
      out += g.default_type->name.str();
    }
  }
  out.push_back('>');
}
}  // namespace
// R4c c5: a template's parameter list (its instances' layouts depend on the
// order).
std::string generic_names(const std::vector<GenericParam>& generics) {
  std::string text;
  AppendGenericNames(text, generics);
  return text;
}

namespace {
// The folded value of constant `c` as interface text, `type=value`. A static
// view literal hashes its bytes (RF1.c), a float prints its bits, an integer
// prints decimal. PF1.c: a checked composite constant tree as text: node kind,
// type, folded leaves (integers as four 64-bit words, floats as bits), children
// in order.
void CompositeConstantText(const Expr& e, std::string& out) {
  if (e.kind == Expr::Integer && e.literal == Expr::Literal::Text) {
    out += "(text ";
    AppendInt(out, e.text.size());
    out.push_back(':');
    out += e.text;
    out.push_back(')');
    return;
  }
  out.push_back('(');
  AppendInt(out, static_cast<int>(e.kind));
  out.push_back(' ');
  out += display_type(e.type);
  out.push_back(' ');
  out += e.text;
  if (e.constant) {
    const Wide value = *e.constant;
    for (int word = 0; word < 4; ++word) {
      out.push_back(' ');
      AppendInt(out, static_cast<uint64_t>(value >> (64 * word)));
    }
  } else if (e.floating_constant) {
    out += " f";
    out += floating_bits(*e.floating_constant);
  }
  if (e.kind == Expr::Variant) {
    out += " v";  // RF2.d.1 (F-034): the tag; an importer copies it
    AppendInt(out, e.symbol);
  }
  for (const auto index : e.field_indices) {
    out += " #";
    AppendInt(out, index);
  }
  for (const auto& arg : e.args) {
    if (arg) {
      CompositeConstantText(*arg, out);
    }
  }
  if (e.count && e.count->constant) {
    out += " x";
    AppendInt(out, static_cast<uint64_t>(*e.count->constant));
  }
  out.push_back(')');
}
void AppendConstantValueText(std::string& out, const Constant& c) {
  if (static_view_literal(
          c)) {  // RF1.c: the bytes enter the hash, not the text
    if (c.expr->literal == Expr::Literal::DirEntries) {
      out += display_type(c.type);
      out += "=dir";
      AppendInt(out, c.expr->args.size());
      for (const auto& arg : c.expr->args) {
        const auto [low, high] = fnv_pair(arg->text);
        out.push_back(':');
        AppendInt(out, arg->text.size());
        out.push_back(':');
        AppendInt(out, low);
        out.push_back(':');
        AppendInt(out, high);
      }
      return;
    }
    const auto [low, high] = fnv_pair(c.expr->text);
    out += display_type(c.type);
    out += "=view";
    AppendInt(out, static_cast<int>(c.expr->literal));
    out.push_back(':');
    AppendInt(out, c.expr->text.size());
    out.push_back(':');
    AppendInt(out, low);
    out.push_back(':');
    AppendInt(out, high);
    return;
  }
  if (c.expr->floating_constant) {
    out += c.type.name.str();
    out.push_back('=');
    out += floating_bits(*c.expr->floating_constant);
    return;
  }
  if (composite_constant(
          c)) {  // PF1.c: importers copy the tree, so all of it is interface
    out += display_type(c.type);
    out.push_back('=');
    CompositeConstantText(*c.expr, out);
    return;
  }
  if (!c.expr->constant) {
    out += c.type.name.str();
    out += "=unfolded";
    return;
  }
  Wide value = *c.expr->constant;
  const bool negative = value < 0;
  if (negative) {
    value = -value;
  }
  char digits[96];
  size_t len = 0;
  do {
    digits[len++] = static_cast<char>('0' + static_cast<int>(value % 10));
    value /= 10;
  } while (value);
  if (negative) {
    digits[len++] = '-';
  }
  out += c.type.name.str();
  out.push_back('=');
  for (size_t i = len; i > 0; --i) {
    out.push_back(digits[i - 1]);
  }
}
// L-7 slice 5 (D1079): a const fn's checked body as interface text. Importers
// run it at compile time (constants, array lengths, static_assert), so editing
// it must rekey them. Locals spell their first-use order, not their checker
// symbol (an unrelated edit renumbers those).
struct ConstFnSpeller {
  std::string& out;
  std::unordered_map<int, int> locals;
  void Symbol(int s) {
    if (s >= 0) {
      out += " $";
      AppendInt(
          out,
          locals.try_emplace(s, static_cast<int>(locals.size())).first->second);
    }
  }
  void Expr(const Expr& e) {
    out.push_back('(');
    AppendInt(out, static_cast<int>(e.kind));
    out.push_back(' ');
    out += e.text;
    out.push_back(' ');
    out += display_type(e.type);
    if (e.constant) {
      const Wide value = *e.constant;
      for (int word = 0; word < 4; ++word) {
        out.push_back(' ');
        AppendInt(out, static_cast<uint64_t>(value >> (64 * word)));
      }
    } else if (e.floating_constant) {
      out += " f";
      out += floating_bits(*e.floating_constant);
    } else {
      if (e.kind == Expr::Cast) {
        out += " as ";
        out += display_type(e.cast_type);
      }
      if (!e.link_name.empty()) {
        out += " @";
        out += e.link_name;
      }
      if (e.kind == Expr::Name) {
        Symbol(e.symbol);
      }
      for (const auto index : e.field_indices) {
        out += " #";
        AppendInt(out, index);
      }
      for (const auto& arg : e.args) {
        if (arg) {
          Expr(*arg);
        }
      }
      if (e.instance_call && e.instance_call->generic) {
        out += " $inst ";
        out += e.instance_call->generic->link_name;
        for (const auto& a : e.instance_call->args) {
          out.push_back('<');
          out += display_type(a);
        }
      }
      for (const auto& arm : e.arms) {
        if (arm) {
          out += " arm:";
          out += arm->variant;
          if (arm->guard) {
            Expr(*arm->guard);
          }
          if (arm->expr) {
            Expr(*arm->expr);
          }
          if (arm->body) {
            Stmt(*arm->body);
          }
        }
      }
    }
    out.push_back(')');
  }
  void Stmt(const Stmt& st) {
    out.push_back('{');
    AppendInt(out, static_cast<int>(st.kind));
    out.push_back(' ');
    out += st.label;
    if (st.kind == Stmt::Binding) {
      Symbol(st.symbol);
    }
    for (const auto* e : {&st.expr, &st.condition, &st.place}) {
      if (*e) {
        Expr(**e);
      } else {
        out += " -";
      }
    }
    for (const auto& child : st.statements) {
      Stmt(*child);
    }
    for (const auto* child :
         {&st.body, &st.otherwise, &st.init, &st.increment}) {
      if (*child) {
        Stmt(**child);
      } else {
        out += " -";
      }
    }
    out.push_back('}');
  }
};
}  // namespace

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
        AppendInt(dst, *a.number);
        dst.push_back(')');
      } else if (a.text) {
        dst += "(\"";
        AppendInt(dst, a.text->size());
        dst.push_back(':');
        dst += *a.text;
        dst.push_back('"');
        for (const auto& more : a.more_texts) {
          dst += ",\"";
          AppendInt(dst, more.size());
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
    AppendBool(parts.layout, storage.copyable);
    parts.layout += " cleanup=";
    AppendBool(parts.layout, storage.cleanup);
    parts.layout += " plain=";
    AppendBool(parts.layout, storage.plain);
    parts.layout += " zero_valid=";
    AppendBool(parts.layout, storage.zero_valid);
    parts.layout.push_back('\n');

    parts.decl += " results=";
    AppendBool(parts.decl, t.contains_result());

    parts.borrow_export += kind_tag;
    parts.borrow_export += nm;
    parts.borrow_export += " released_linear=";
    AppendBool(parts.borrow_export, storage.released_linear);
    parts.borrow_export += " interior=";
    AppendBool(parts.borrow_export, storage.interior);
    parts.borrow_export += " borrows=";
    AppendBool(parts.borrow_export, storage.borrows);
    parts.borrow_export += " mutable_borrows=";
    AppendBool(parts.borrow_export, storage.mutable_borrows);
    parts.borrow_export += " loan_drop=";
    AppendBool(parts.borrow_export, storage.loan_drop);
    parts.borrow_export += " share=";
    AppendBool(parts.borrow_export, storage.share);
    parts.borrow_export += " transfer=";
    AppendBool(parts.borrow_export, storage.transfer);
    parts.borrow_export += " reload_safe=";
    AppendBool(parts.borrow_export, storage.reload_safe);
    parts.borrow_export += " strict_promises=";
    AppendBool(parts.borrow_export, strict_capability_promises_enabled());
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
          AppendInt(parts.borrow_export, need);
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
          AppendInt(parts.borrow_export, need);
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
    AppendBool(parts.decl, enumeration.public_symbol);
    append_caps(enumeration.type.caps(), enumeration.type,
                enumeration.cap_formulas, !enumeration.generics.empty(),
                "enum ", enumeration.name);
    append_cap_contracts(enumeration);
    parts.layout += "enum ";
    parts.layout += enumeration.name;
    parts.layout += " drop=";
    AppendBool(parts.layout, enumeration.destructor != nullptr);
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
        AppendBool(parts.decl, field.public_symbol);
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
    AppendBool(parts.decl, structure.public_symbol);
    append_caps(structure.type.caps(), structure.type, structure.cap_formulas,
                !structure.generics.empty(), "struct ", structure.name);
    append_cap_contracts(structure);
    parts.layout += "struct ";
    parts.layout += structure.name;
    parts.layout += " destructor=";
    AppendBool(parts.layout, structure.destructor != nullptr);
    parts.layout += " c=";
    AppendBool(parts.layout, structure.c_layout);
    parts.layout += " u=";
    AppendBool(parts.layout, structure.c_union);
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
      AppendBool(parts.decl, field.public_symbol);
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
    AppendBool(parts.decl, g.mutable_binding);
    parts.decl += " tls=";
    AppendBool(parts.decl, g.per_thread);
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
      AppendBool(parts.decl, r.unsafe_function);
      parts.decl += " never=";
      AppendBool(parts.decl, r.never_result);
      parts.decl += " async=";
      AppendBool(parts.decl, r.async_function);
      parts.decl += r.has_default_body ? "=default;" : ";";
    }
    parts.decl += "}\n";
  }
  const auto spell = [](const auto& self, std::string& to,
                        const Type& t) -> void {
    to += t.name.str();
    to.push_back('/');
    AppendInt(to, static_cast<int>(t.form));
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
      speller.Stmt(*f.body);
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
      speller.Stmt(*f.body);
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
      AppendBool(parts.decl, f.receiver);
      parts.decl += " abi=";
      AppendInt(parts.decl, static_cast<int>(f.c_abi));
      parts.decl += abi_name(f.abi);
      parts.decl += " references=";
      if (f.borrow_source) {
        parts.decl += "from:";
        AppendInt(parts.decl, *f.borrow_source);
        for (const size_t field : f.borrow_field) {
          parts.decl.push_back('.');
          AppendInt(parts.decl, field);
        }
        if (f.borrow_sources_more) {
          for (const size_t more : *f.borrow_sources_more) {
            parts.decl.push_back(',');
            AppendInt(parts.decl, more);
          }
        }
      } else {
        parts.decl += "non_escaping";
      }
      parts.decl += " unsafe=";
      AppendBool(parts.decl, f.unsafe_function);
      parts.decl += " never=";
      AppendBool(parts.decl, f.never_result);
      parts.decl += " async=";
      AppendBool(parts.decl, f.async_function);
      if (f.async_function && !TaskPolicy(f).empty()) {
        parts.decl += " task=";
        parts.decl += TaskPolicy(f);
      }
      parts.decl += " const=";
      AppendBool(parts.decl, f.const_fn);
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
        AppendBool(parts.borrow_export, pi < f.replaces_parameters.size() &&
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
  parts.decl += imported_symbol_identities(program, unit_idx, true);
  return parts;
}

std::string interface_text(const Module& module) {
  std::string out;
  out.reserve(512 + module.functions.size() * 128 +
              module.structures.size() * 128 +
              module.enumerations.size() * 128);
  out += module.name;
  out.push_back('\n');
  // H3.1b (D693, L30): built-in directives change layout, private fields
  // included.
  const auto directives = [&](const std::vector<BuiltinAnnotation>& list) {
    for (const auto& a : list) {
      out += " @";
      out += a.space;
      out += "::";
      out += a.name;
      if (a.number) {
        out.push_back('(');
        AppendInt(out, *a.number);
        out.push_back(')');
      } else if (a.text) {
        out += "(\"";
        AppendInt(out, a.text->size());
        out.push_back(':');
        out += *a.text;
        out.push_back('"');
        for (const auto& more : a.more_texts) {
          out += ",\"";
          AppendInt(out, more.size());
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
      if (!ua.resolved_struct.empty()) {
        out += " @@";
        out += ua.resolved_struct;
        out.push_back('=');
        out += ua.canonical_value;
      }
    }
  };
  const auto caps_summary = [&](const Caps& storage, const Type& t,
                                const CapFormulas& formulas, bool is_generic) {
    out += " copyable=";
    AppendBool(out, storage.copyable);
    out += " cleanup=";
    AppendBool(out, storage.cleanup);
    out += " results=";
    AppendBool(out, t.contains_result());
    out += " released_linear=";
    AppendBool(out, storage.released_linear);
    out += " interior=";
    AppendBool(out, storage.interior);
    out += " borrows=";
    AppendBool(out, storage.borrows);
    out += " mutable_borrows=";
    AppendBool(out, storage.mutable_borrows);
    out += " loan_drop=";
    AppendBool(out, storage.loan_drop);
    out += " share=";
    AppendBool(out, storage.share);
    out += " transfer=";
    AppendBool(out, storage.transfer);
    out += " reload_safe=";
    AppendBool(out, storage.reload_safe);
    out += " plain=";
    AppendBool(out, storage.plain);
    out += " zero_valid=";
    AppendBool(out, storage.zero_valid);
    out += " strict_promises=";
    AppendBool(out, strict_capability_promises_enabled());
    if (is_generic && formulas.valid) {
      out += " formulas=";
      out += formulas.canonical_text();
    }
  };
  const auto cap_contracts = [&](const auto& decl) {
    if (decl.not_share) {
      out += " !share";
    }
    if (decl.not_transfer) {
      out += " !transfer";
    }
    if (decl.not_reload_safe) {
      out += " !reload_safe";
    }
    if (decl.not_copy) {
      out += " !copy";
    }
    if (decl.promised_copy) {
      out += " promised_copy";
      if (!decl.copy_needs.empty()) {
        out.push_back('[');
        for (const uint8_t need : decl.copy_needs) {
          AppendInt(out, need);
          out.push_back(',');
        }
        out.push_back(']');
      }
    }
    if (decl.promised_plain) {
      out += " promised_plain";
      if (!decl.plain_needs.empty()) {
        out.push_back('[');
        for (const uint8_t need : decl.plain_needs) {
          AppendInt(out, need);
          out.push_back(',');
        }
        out.push_back(']');
      }
    }
  };
  for (const auto& enumeration : module.enumerations) {
    out += "enum ";
    out += enumeration.name;
    AppendGenericNames(out, enumeration.generics);
    out += " public=";
    AppendBool(out, enumeration.public_symbol);
    caps_summary(enumeration.type.caps(), enumeration.type,
                 enumeration.cap_formulas, !enumeration.generics.empty());
    cap_contracts(enumeration);
    // D-P2.20 audit: `linear` (E0208) / `ref` (E0207) decide an importer's
    // check.
    if (enumeration.linear) {
      out += " linear";
    }
    if (enumeration.ref_enum) {
      out += " ref";
    }
    directives(enumeration.annotations);
    user_annotations(enumeration.user_annotations);
    out += " {";
    for (const auto& variant : enumeration.variants) {
      // An inactive (gated off) variant keeps its tag but no importer may name
      // it.
      out += variant.name;
      if (variant.inactive) {
        out += " off";
      }
      user_annotations(variant.user_annotations);
      out += variant.wraps ? " wraps{" : "{";
      for (const auto& field : variant.fields) {
        out += field.name;
        out.push_back(':');
        out += field.type.name.str();
        out += " public=";
        AppendBool(out, field.public_symbol);
        user_annotations(field.user_annotations);
        out.push_back(';');
      }
      out.push_back('}');
    }
    out += "}\n";
  }
  for (const auto& structure : module.structures) {
    // Private layout dependencies also affect the representation of public
    // aggregates.
    out += "struct ";
    out += structure.name;
    AppendGenericNames(out, structure.generics);
    out += " public=";
    AppendBool(out, structure.public_symbol);
    caps_summary(structure.type.caps(), structure.type, structure.cap_formulas,
                 !structure.generics.empty());
    out += " destructor=";
    AppendBool(out, structure.destructor != nullptr);
    out += " c=";  // H3.1b2: C layout is part of the ABI
    AppendBool(out, structure.c_layout);
    out += " u=";
    AppendBool(out, structure.c_union);
    out += " linear=";  // DF.4a: must-consume (crux-deep-12)
    AppendBool(out, structure.linear);
    cap_contracts(structure);
    if (structure.distinct) {
      out += " distinct";  // H3.1c: D is T's ABI, and no fields / initializer
                           // (D705)
    }
    // D-P2.20 audit: kinds an importer's check reads (E0207 ref storage,
    // reflect queries, opaque use), and a c enum's members, whose values an
    // importer folds (`E.a`).
    if (structure.ref_struct) {
      out += " ref";
    }
    if (structure.reflect) {
      out += " reflect";
    }
    if (structure.c_opaque) {
      out += " opaque";
    }
    if (structure.c_enum) {
      out += " cenum";
      for (const auto& member : structure.c_enum_members) {
        out.push_back(' ');
        out += member.name;
        out.push_back('=');
        out += member.value;
      }
    }
    directives(structure.annotations);
    user_annotations(structure.user_annotations);
    out += " {";
    for (const auto& field : structure.fields) {
      out += field.name;
      out.push_back(':');
      out += field.type.name.str();
      out += " public=";
      AppendBool(out, field.public_symbol);
      if (field.package_only) {
        out += " pkg";  // D1106: importers' field access depends on it
      }
      if (field.has_default) {
        // RF1.a: the hidden `$default$` constant is private, but an importer
        // copies its folded value, so a changed or removed default must rekey
        // the importers.
        const auto hidden = default_constant_name(structure.name, field.name);
        if (module.constant_index) {
          if (const auto ci = module.constant_index->find(hidden);
              ci != module.constant_index->end() &&
              ci->second < module.constants.size()) {
            out += " default ";
            AppendConstantValueText(out, module.constants[ci->second]);
          }
        } else {
          for (const auto& c : module.constants) {
            if (c.name == hidden) {
              out += " default ";
              AppendConstantValueText(out, c);
              break;
            }
          }
        }
      }
      directives(field.annotations);
      user_annotations(field.user_annotations);
      out.push_back(';');
    }
    out += "}\n";
  }
  for (const auto& c : module.constants) {
    // D-P2.20 (b5 verifier): a conformance's `const X.NAME` (the only dotted
    // constant name) is read by importers through a bound (`T.NAME` in an
    // instance they build) whatever its visibility, so a private one is surface
    // too; ` private` keeps a pub
    // -> private edit rekeying the importers that name `b::X.NAME` directly.
    if (c.public_symbol || c.name.find('.') != std::string::npos) {
      out += "const ";
      out += c.name;
      out.push_back(':');
      AppendConstantValueText(out, c);
      if (!c.public_symbol) {
        out += " private";
      }
      out.push_back('\n');
    }
  }
  for (const auto& alias : module.aliases) {
    if (alias.public_symbol && alias.resolved) {
      // A generic alias spells its parameters: `type V<A,B>=Pair<A, B>` and
      // `type V<B,A>=Pair<A, B>` expand differently (D474).
      out += "type ";
      out += alias.name;
      AppendGenericNames(out, alias.generics);
      out.push_back('=');
      out += alias.resolved->name.str();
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
  for (const auto& g : module.globals) {
    if (!g.public_symbol || (!g.is_static && !g.c_extern)) {
      continue;
    }
    out += g.c_extern ? "extern " : "static ";
    out += g.name;
    out.push_back(':');
    out += g.type.name.str();
    out += " link=";
    out += g.link_name;
    out += " var=";
    AppendBool(out, g.mutable_binding);
    out += " tls=";
    AppendBool(out, g.per_thread);
    directives(g.annotations);
    out.push_back('\n');
  }
  // SO.2 (D939): `pub(std)` names refuse importers outside shipped std (E0111).
  for (const auto& [name, written] : module.std_only) {
    (void)written;
    out += "std_only ";
    out += name;
    out.push_back('\n');
  }
  // D1106: `pub(pkg)` names refuse importers of other packages (E0111).
  for (const auto& [name, written] : module.pkg_only) {
    (void)written;
    out += "pkg_only ";
    out += name;
    out.push_back('\n');
  }
  // R4c c2: an impl elsewhere checks against these (unresolved spellings, Self
  // kept); a module without interfaces / impls keeps its text byte for byte
  // (D567).
  for (const auto& interface : module.interfaces) {
    if (!interface.public_symbol) {
      continue;
    }
    // D-P2.20 audit: generics with their bounds / defaults, associated type
    // bounds, associated consts and every requirement flag an impl or a caller
    // elsewhere checks.
    if (interface.unsafe_interface) {
      out += "unsafe ";
    }
    out += "interface ";
    out += interface.name;
    AppendGenericNames(out, interface.generics);
    directives(interface.annotations);
    out += " {";
    for (const auto& a : interface.types) {
      out += a.ref ? "ref type " : "type ";  // DF.3b, crux-deep-9
      out += a.name;
      AppendGenericNames(out, a.bound);
      out.push_back(';');
    }
    for (const auto& c : interface.constants) {
      out += "const ";
      out += c.name;
      out.push_back(':');
      out += c.type.name.str();
      out.push_back(';');
    }
    for (const auto& r : interface.requirements) {
      out += "fn ";
      out += r.name;
      AppendGenericNames(out, r.generics);
      out.push_back('(');
      for (const auto& p : r.parameters) {
        if (p.params) {
          out += "params ";
        }
        out += p.type.name.str();
        out.push_back(',');
      }
      out += "):";
      out += r.result.name.str();
      out += " from=";
      out += r.borrow_from;
      for (const auto& more : r.borrow_from_more) {
        out.push_back(',');
        out += more;
      }
      for (const auto& field : r.borrow_from_fields) {
        out.push_back('.');
        out += field;
      }
      out += " unsafe=";
      AppendBool(out, r.unsafe_function);
      out += " never=";
      AppendBool(out, r.never_result);
      out += " async=";
      AppendBool(out, r.async_function);
      out += r.has_default_body ? "=default;" : ";";
    }
    out += "}\n";
  }
  // IS1 A2: list conformances WITH interface args (`Into<A>` vs `Into<B>`
  // differ) and the module-scope associated types they map through (D475).
  const auto spell = [](const auto& self, std::string& to,
                        const Type& t) -> void {
    to += t.name.str();
    to.push_back('/');
    AppendInt(to, static_cast<int>(t.form));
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
    out += "conform ";
    if (c.unsafe_marker) {
      out += "unsafe ";
    }
    written(out, c.interface_type);
    out += " for ";
    written(out, c.target);
    // H4.1b: a conditional head decides which instances opt in. Foreign
    // statements resolve a copy of their parameters on the statement record.
    const auto& head =
        c.statement_record &&
                *c.statement_record < module.statement_records.size()
            ? module.statement_records[*c.statement_record].statement_generics
            : c.statement_generics;
    for (const auto& p : head) {
      out.push_back(' ');
      out += p.name;
      out.push_back(':');
      for (size_t i = 0; i < p.bounds.size(); ++i) {
        out += p.bounds[i];
        if (i < p.bound_args.size() && p.bound_args[i]) {
          out.push_back('<');
          for (const auto& argument : *p.bound_args[i]) {
            written(out, argument.type);
            out.push_back(',');
          }
          out.push_back('>');
        }
        out.push_back('+');
      }
      // Include the canonical operand as well. A private alias can change
      // its target while the exported head keeps its original spelling.
      for (const auto& arguments : p.interface_args) {
        for (const auto& argument : arguments) {
          out.push_back('=');
          written(out, argument);
        }
      }
    }
    if (c.statement) {
      out += " stmt";
      // D475: a generic instance elsewhere maps `T.Name` through a statement's
      // resolved associated types, so a changed one must change the key (IS1
      // A5: was the legacy `impl` line).
      if (c.statement_record &&
          *c.statement_record < module.statement_records.size()) {
        for (const auto& a :
             module.statement_records[*c.statement_record].types) {
          out += " type ";
          out += a.name;
          out.push_back('=');
          out += a.resolved ? a.resolved->name.str() : std::string_view("?");
          out.push_back(';');
        }
      }
    }
    out.push_back('\n');
  }
  for (const auto& d : module.associated_definitions) {
    out += "assoc ";
    out += d.owner.name.str();
    out.push_back('.');
    if (d.interface) {
      written(out, *d.interface);
      out.push_back('.');
    }
    out += d.name;
    out.push_back('=');
    out += d.resolved ? d.resolved->name.str() : std::string_view("?");
    out.push_back('\n');
  }
  for (const auto& f : module.functions) {
    // L-7 slice 5 (D1079): every const fn body, private ones too (a pub const
    // fn reaches them, and the interpreter runs them for importers).
    if (f.const_fn && f.body) {
      ConstFnSpeller speller{out, {}};
      out += "const fn ";
      out += f.link_name;
      out.push_back(' ');
      for (const auto& p : f.parameters) {
        speller.Symbol(p.symbol);
      }
      speller.Stmt(*f.body);
      out.push_back('\n');
    }
    if (f.public_symbol) {
      // IS1 A6: a qualified member under its key (its link name changes with
      // it).
      out += "fn ";
      if (f.conformance_qualifier) {
        out += qualified_member_name(f);
      } else {
        out += f.name;
      }
      AppendGenericNames(out, f.generics);
      // R5c.1 (D-R5c.11, crux-deep-10): a bound edit (a bounded member's added
      // `T: Eq`) changes which calls an importer may make, so it rekeys the
      // importer.
      for (const auto& g : f.generics) {
        if (g.requires_value) {
          out += " requires-value(" + g.name + ")";
        }
        for (const auto& b : g.bounds) {
          out.push_back(' ');
          out += g.name;
          out.push_back(':');
          out += b;
        }
      }
      out.push_back('(');
      for (const auto& p : f.parameters) {
        // D-P2.20 audit: a `params` slice packs the caller's trailing
        // arguments.
        if (p.params) {
          out += "params ";
        }
        out += p.type.name.str();
        out.push_back(',');
      }
      if (f.c_variadic) {
        out += "...,";
      }
      // H6.1: the calling convention changes every importer's call sequence.
      out += "):";
      out += f.result.name.str();
      out += " receiver=";
      AppendBool(out, f.receiver);
      out += " abi=";
      AppendInt(out, static_cast<int>(f.c_abi));
      out += abi_name(f.abi);
      out += " references=";
      if (f.borrow_source) {
        out += "from:";
        AppendInt(out, *f.borrow_source);
        for (const size_t field : f.borrow_field) {
          out.push_back('.');
          AppendInt(out, field);
        }
        // D-P2.20 audit (R4-14): `from a, b` -- the caller's borrow check
        // unions every listed input's loans.
        if (f.borrow_sources_more) {
          for (const size_t more : *f.borrow_sources_more) {
            out.push_back(',');
            AppendInt(out, more);
          }
        }
      } else {
        out += "non_escaping";
      }
      if (f.borrow_carried) {
        out += " carried";
      }
      if (f.receiver_view_written) {
        out += " rview=";
        for (size_t i = 0; i < f.receiver_view_entries.size(); ++i) {
          if (i != 0) {
            out.push_back(',');
          }
          out += f.receiver_view_entries[i];
        }
      }
      out += " replace=";
      for (size_t pi = 0; pi < f.parameters.size(); ++pi) {
        AppendBool(out, pi < f.replaces_parameters.size() &&
                            f.replaces_parameters[pi]);
      }
      // P2 b4: every flag an importer's call check reads (E0830 unsafe, E0851
      // target features, reachability after a `never` call, `await` on an async
      // / gen call): the module summaries predict the importer's check from
      // this surface alone.
      out += " unsafe=";
      AppendBool(out, f.unsafe_function);
      out += " never=";
      AppendBool(out, f.never_result);
      out += " async=";
      AppendBool(out, f.async_function);
      if (f.async_function && !TaskPolicy(f).empty()) {
        out += " task=";
        out += TaskPolicy(f);
      }
      out += " const=";
      AppendBool(out, f.const_fn);
      out += " features=";
      for (const auto& feature : f.target_features) {
        out += feature;
        out.push_back(',');
      }
      // D-P2.20 audit: an `extern` / `export C fn` is called by its C symbol
      // (`@link::name`), which no other surface field spells.
      if (f.c_abi != Function::CAbi::None) {
        out += " link=";
        out += f.link_name;
        directives(f.annotations);
      }
      user_annotations(f.user_annotations);
      out.push_back('\n');
      // D787 (crux-deep-11): an importer's lowering inlines a projection body,
      // so the body is interface: editing it rekeys every importer.
      if (const auto* body = inline_projection(f)) {
        out += "inline ";
        out += f.link_name;
        out.push_back(' ');
        out += projection_text(f, *body);
        out.push_back('\n');
      }
    }
  }
  return out;
}
namespace {
// D787: the whitelist of inline_projection: reads of parameters, fields, view
// lengths / data pointers, pointer casts and StringView bytes. None calls,
// allocates, checks or panics, so the value is the same wherever it is computed
// and lowering needs no source position for it.
bool ProjectionExpr(const Function& f, const Expr& e) {
  if (e.constant || e.floating_constant) {
    return false;
  }
  const auto operand = [&](size_t count) {
    return e.args.size() == count && e.args[0] && ProjectionExpr(f, *e.args[0]);
  };
  switch (e.kind) {
    case Expr::Name:
      return e.link_name.empty() && e.dyn_slot == -1 && e.args.empty() &&
             std::ranges::any_of(f.parameters, [&](const Parameter& p) {
               return p.symbol == e.symbol;
             });
    case Expr::Member:
      return !e.field_indices.empty() && operand(1);
    case Expr::Dereference:
      return e.args.size() == 1 && e.args[0] && !e.args[0]->type.pointer() &&
             operand(1);
    case Expr::Length:
      return operand(1);
    case Expr::PointerMethod:
      return (e.text == "as_ptr" || e.text == "cast" ||
              e.text == "cast_const") &&
             operand(1);
    case Expr::Cast:
      return e.args.size() == 1 && e.args[0] && e.args[0]->type.string_view() &&
             operand(1);
    default:
      return false;
  }
}
void ProjectionSpell(const Function& f, const Expr& e, std::string& out) {
  out += std::to_string(static_cast<int>(e.kind));
  out += ':';
  // A parameter read spells its index (below), not its name: renaming a
  // parameter is not an interface change and must not rekey importers.
  if (e.kind != Expr::Name) {
    out += e.text;
  }
  out += ':';
  out += e.type.name.str();
  for (const size_t index : e.field_indices) {
    out += '.';
    out += std::to_string(index);
  }
  if (e.kind == Expr::Name) {
    for (size_t i = 0; i < f.parameters.size(); ++i) {
      if (f.parameters[i].symbol == e.symbol) {
        out += "#" + std::to_string(i);
      }
    }
  }
  out += '(';
  for (const auto& arg : e.args) {
    ProjectionSpell(f, *arg, out);
    out += ',';
  }
  out += ')';
}
}  // namespace
const Expr* inline_projection(const Function& f) {
  if (f.test || f.bench || f.builtin || f.placeholder || f.poisoned ||
      f.partial_body || f.closure || f.instance || f.never_result ||
      f.unsafe_function || f.c_abi != Function::CAbi::None ||
      !f.generics.empty() || f.owner_generics != 0 ||
      f.inline_hint == "noinline" || !f.body || f.body->kind != Stmt::Block ||
      f.body->statements.size() != 1 || f.result.needs_cleanup() ||
      f.result.name == "void") {
    return nullptr;
  }
  const auto& only = *f.body->statements[0];
  if (only.kind != Stmt::Return || !only.expr) {
    return nullptr;
  }
  for (const auto& p : f.parameters) {
    if (p.symbol < 0 || p.raw_address || p.params || p.type.needs_cleanup()) {
      return nullptr;
    }
  }
  return ProjectionExpr(f, *only.expr) ? only.expr.get() : nullptr;
}
std::string projection_text(const Function& f, const Expr& body) {
  std::string text;
  ProjectionSpell(f, body, text);
  return text;
}

}  // namespace crux
