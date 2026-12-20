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
        AppendSurfaceInt(out, *a.number);
        out.push_back(')');
      } else if (a.text) {
        out += "(\"";
        AppendSurfaceInt(out, a.text->size());
        out.push_back(':');
        out += *a.text;
        out.push_back('"');
        for (const auto& more : a.more_texts) {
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
    AppendSurfaceBool(out, storage.m_Copyable);
    out += " cleanup=";
    AppendSurfaceBool(out, storage.m_Cleanup);
    out += " results=";
    AppendSurfaceBool(out, t.contains_result());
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
          AppendSurfaceInt(out, need);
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
          AppendSurfaceInt(out, need);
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
    AppendSurfaceBool(out, enumeration.public_symbol);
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
        AppendSurfaceBool(out, field.public_symbol);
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
    AppendSurfaceBool(out, structure.public_symbol);
    caps_summary(structure.type.caps(), structure.type, structure.cap_formulas,
                 !structure.generics.empty());
    out += " destructor=";
    AppendSurfaceBool(out, structure.destructor != nullptr);
    out += " c=";  // H3.1b2: C layout is part of the ABI
    AppendSurfaceBool(out, structure.c_layout);
    out += " u=";
    AppendSurfaceBool(out, structure.c_union);
    out += " linear=";  // DF.4a: must-consume (crux-deep-12)
    AppendSurfaceBool(out, structure.linear);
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
      AppendSurfaceBool(out, field.public_symbol);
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
    AppendSurfaceBool(out, g.mutable_binding);
    out += " tls=";
    AppendSurfaceBool(out, g.per_thread);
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
      AppendSurfaceBool(out, r.unsafe_function);
      out += " never=";
      AppendSurfaceBool(out, r.never_result);
      out += " async=";
      AppendSurfaceBool(out, r.async_function);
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
      speller.SpellStmt(*f.body);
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
      AppendSurfaceBool(out, f.receiver);
      out += " abi=";
      AppendSurfaceInt(out, static_cast<int>(f.c_abi));
      out += Agni::AbiName(f.abi);
      out += " references=";
      if (f.borrow_source) {
        out += "from:";
        AppendSurfaceInt(out, *f.borrow_source);
        for (const size_t field : f.borrow_field) {
          out.push_back('.');
          AppendSurfaceInt(out, field);
        }
        // D-P2.20 audit (R4-14): `from a, b` -- the caller's borrow check
        // unions every listed input's loans.
        if (f.borrow_sources_more) {
          for (const size_t more : *f.borrow_sources_more) {
            out.push_back(',');
            AppendSurfaceInt(out, more);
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
        AppendSurfaceBool(out, pi < f.replaces_parameters.size() &&
                                   f.replaces_parameters[pi]);
      }
      // P2 b4: every flag an importer's call check reads (E0830 unsafe, E0851
      // target features, reachability after a `never` call, `await` on an async
      // / gen call): the module summaries predict the importer's check from
      // this surface alone.
      out += " unsafe=";
      AppendSurfaceBool(out, f.unsafe_function);
      out += " never=";
      AppendSurfaceBool(out, f.never_result);
      out += " async=";
      AppendSurfaceBool(out, f.async_function);
      if (f.async_function && !TaskPolicy(f).empty()) {
        out += " task=";
        out += TaskPolicy(f);
      }
      out += " const=";
      AppendSurfaceBool(out, f.const_fn);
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

}  // namespace Agni
