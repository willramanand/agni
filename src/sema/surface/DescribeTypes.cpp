#include "sema/surface/DescribeInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Projection.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"
#include "support/Fingerprint.hpp"

namespace Agni {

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

// R4c c5: a template's parameter list (its instances' layouts depend on the
// order).
std::string generic_names(const std::vector<GenericParam>& generics) {
  std::string text;
  AppendGenericNames(text, generics);
  return text;
}

// The folded value of constant `c` as interface text, `type=value`. A static
// view literal hashes its bytes (RF1.c), a float prints its bits, an integer
// prints decimal. PF1.c: a checked composite constant tree as text: node kind,
// type, folded leaves (integers as four 64-bit words, floats as bits), children
// in order.
void CompositeConstantText(const Expr& e, std::string& out) {
  if (e.kind == Expr::Integer && e.literal == Expr::Literal::Text) {
    out += "(text ";
    AppendSurfaceInt(out, e.text.size());
    out.push_back(':');
    out += e.text;
    out.push_back(')');
    return;
  }
  out.push_back('(');
  AppendSurfaceInt(out, static_cast<int>(e.kind));
  out.push_back(' ');
  out += display_type(e.type);
  out.push_back(' ');
  out += e.text;
  if (e.constant) {
    const Wide value = *e.constant;
    for (int word = 0; word < 4; ++word) {
      out.push_back(' ');
      AppendSurfaceInt(out, static_cast<uint64_t>(value >> (64 * word)));
    }
  } else if (e.floating_constant) {
    out += " f";
    out += floating_bits(*e.floating_constant);
  }
  if (e.kind == Expr::Variant) {
    out += " v";  // RF2.d.1 (F-034): the tag; an importer copies it
    AppendSurfaceInt(out, e.symbol);
  }
  for (const auto index : e.field_indices) {
    out += " #";
    AppendSurfaceInt(out, index);
  }
  for (const auto& arg : e.args) {
    if (arg) {
      CompositeConstantText(*arg, out);
    }
  }
  if (e.count && e.count->constant) {
    out += " x";
    AppendSurfaceInt(out, static_cast<uint64_t>(*e.count->constant));
  }
  out.push_back(')');
}

void AppendConstantValueText(std::string& out, const Constant& c) {
  if (static_view_literal(
          c)) {  // RF1.c: the bytes enter the hash, not the text
    if (c.expr->literal == Expr::Literal::DirEntries) {
      out += display_type(c.type);
      out += "=dir";
      AppendSurfaceInt(out, c.expr->args.size());
      for (const auto& arg : c.expr->args) {
        const auto [low, high] = FnvPair(arg->text);
        out.push_back(':');
        AppendSurfaceInt(out, arg->text.size());
        out.push_back(':');
        AppendSurfaceInt(out, low);
        out.push_back(':');
        AppendSurfaceInt(out, high);
      }
      return;
    }
    const auto [low, high] = FnvPair(c.expr->text);
    out += display_type(c.type);
    out += "=view";
    AppendSurfaceInt(out, static_cast<int>(c.expr->literal));
    out.push_back(':');
    AppendSurfaceInt(out, c.expr->text.size());
    out.push_back(':');
    AppendSurfaceInt(out, low);
    out.push_back(':');
    AppendSurfaceInt(out, high);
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

void ConstFnSpeller::Symbol(int s) {
  if (s >= 0) {
    out += " $";
    AppendSurfaceInt(
        out,
        locals.try_emplace(s, static_cast<int>(locals.size())).first->second);
  }
}

void ConstFnSpeller::SpellExpr(const Expr& e) {
  out.push_back('(');
  AppendSurfaceInt(out, static_cast<int>(e.kind));
  out.push_back(' ');
  out += e.text;
  out.push_back(' ');
  out += display_type(e.type);
  if (e.constant) {
    const Wide value = *e.constant;
    for (int word = 0; word < 4; ++word) {
      out.push_back(' ');
      AppendSurfaceInt(out, static_cast<uint64_t>(value >> (64 * word)));
    }
  } else if (e.floating_constant) {
    out += " f";
    out += floating_bits(*e.floating_constant);
  } else {
    if (e.kind == Expr::Cast) {
      out += " as ";
      out += display_type(e.cast_type);
    }
    if (!e.link_name.Empty()) {
      out += " @";
      out += e.link_name;
    }
    if (e.kind == Expr::Name) {
      Symbol(e.symbol);
    }
    for (const auto index : e.field_indices) {
      out += " #";
      AppendSurfaceInt(out, index);
    }
    for (const auto& arg : e.args) {
      if (arg) {
        SpellExpr(*arg);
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
          SpellExpr(*arm->guard);
        }
        if (arm->expr) {
          SpellExpr(*arm->expr);
        }
        if (arm->body) {
          SpellStmt(*arm->body);
        }
      }
    }
  }
  out.push_back(')');
}

void ConstFnSpeller::SpellStmt(const Stmt& st) {
  out.push_back('{');
  AppendSurfaceInt(out, static_cast<int>(st.kind));
  out.push_back(' ');
  out += st.label;
  if (st.kind == Stmt::Binding) {
    Symbol(st.symbol);
  }
  for (const auto* e : {&st.expr, &st.condition, &st.place}) {
    if (*e) {
      SpellExpr(**e);
    } else {
      out += " -";
    }
  }
  for (const auto& child : st.statements) {
    SpellStmt(*child);
  }
  for (const auto* child : {&st.body, &st.otherwise, &st.init, &st.increment}) {
    if (*child) {
      SpellStmt(**child);
    } else {
      out += " -";
    }
  }
  out.push_back('}');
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
      return e.link_name.Empty() && e.dyn_slot == -1 && e.args.empty() &&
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

}  // namespace Agni
