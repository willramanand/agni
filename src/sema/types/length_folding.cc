#include "sema/types/length_folding.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "const_eval.hpp"
#include "diagnostic_rules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "ir/builder.h"
#include "ir/checked_shape.h"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "sema/body/worker_context.h"
#include "sema/generics/const_evaluation.h"
#include "sema/generics/parameter_lookup.h"
#include "sema/lookup_diagnostics.h"
#include "sema/member_lookup.h"
#include "sema/passes/deprecation.h"
#include "sema/substitution.h"
#include "sema/types/layout_queries.h"
#include "sema/types/resolve.h"
#include "sema/visibility.h"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Annotations.hpp"

namespace Agni {

namespace {
// Folds an array length: integer literals, integer const items, layout queries
// (D671) and
// + - * / with parentheses. Every operand and intermediate stays in [0, 2^64);
// recursion is bounded by the parser's expression depth limit. Set when a fold
// reached a template's own const parameter (placeholder 1): arithmetic over it
// is checked per instance, not on the template (`u8[N - 2]` is valid for N >=
// 2).
thread_local bool fold_placeholder = false;
// L-7 slice 3: the ready const fn (checked body, v1 subset) `name` spells from
// `unit`.
const Function* ReadyConstFn(Program& program, Unit& unit,
                             const std::string& name) {
  const Module* owner = &unit.module;
  std::string member = name;
  if (const auto selected = FindModuleMember(program, unit, name)) {
    owner = selected->first;
    member = selected->second;
  }
  for (const auto& f : owner->functions) {
    if (f.name == member && f.const_fn && f.const_ready) {
      return &f;
    }
  }
  return nullptr;
}
E MakeLengthInt(Wide value, Span span) {
  auto out = make_expr();
  out->kind = Expr::Integer;
  out->span = span;
  out->text = const_argument_text(value);
  out->constant = value;
  return out;
}
E MakeLengthName(std::string name, Span span) {
  auto out = make_expr();
  out->kind = Expr::Name;
  out->span = span;
  out->text = std::move(name);
  return out;
}
E MakeLengthUnary(std::string op, E inner, Span span) {
  auto out = make_expr();
  out->kind = Expr::Unary;
  out->span = span;
  out->text = std::move(op);
  out->args.push_back(std::move(inner));
  return out;
}
E MakeLengthBinary(std::string op, E lhs, E rhs, Span span) {
  auto out = make_expr();
  out->kind = Expr::Binary;
  out->span = span;
  out->text = std::move(op);
  out->args.push_back(std::move(lhs));
  out->args.push_back(std::move(rhs));
  return out;
}
template <typename FailFn>
Wide EvalLengthBinary(Wide a, Wide b, std::string_view op,
                      const FailFn& invalid) {
  const Wide limit = (Wide{1} << 64) - 1;
  if (op == "+") {
    if (a + b > limit) {
      invalid("overflow");
      return 0;
    }
    return a + b;
  }
  if (op == "-") {
    if (a < b) {
      invalid("negative result");
      return 0;
    }
    return a - b;
  }
  if (op == "*") {
    if (b != 0 && a > limit / b) {
      invalid("overflow");
      return 0;
    }
    return a * b;
  }
  if (b == 0) {
    invalid("division by zero");
    return 0;
  }
  return a / b;
}
LengthFold SubstituteLengthNode(
    const Expr& e, const std::function<const Type*(std::string_view)>& lookup,
    Source* source) {
  auto invalid = [&](const std::string& what) -> void {
    const std::string msg = "invalid array length arithmetic: " + what;
    if (source) {
      RecordThreadStop(*source, "E0501", msg, e.span);
      return;
    }
    std::fprintf(stderr, "internal error: %s\n", msg.c_str());
    std::fflush(stderr);
    std::abort();
  };
  switch (e.kind) {
    case Expr::Integer:
      return {*e.constant, nullptr};
    case Expr::Name:
      if (const Type* bound = lookup(e.text)) {
        if (IsConstArgument(*bound)) {
          const Wide value = const_argument_value(*bound);
          if (value < 0) {
            invalid("const parameter '" + e.text + "' is negative");
            return {};
          }
          return {value, nullptr};
        }
        if (bound->form == Type::Parameter) {
          return {1, MakeLengthName(bound->name.str(), e.span)};
        }
      }
      return {1, MakeLengthName(e.text, e.span)};
    case Expr::Unary: {
      LengthFold inner = SubstituteLengthNode(*e.args[0], lookup, source);
      if (HasThreadBail()) {
        return {};
      }
      if (inner.expr) {
        return {0, MakeLengthUnary(e.text, std::move(inner.expr), e.span)};
      }
      if (inner.value != 0) {
        invalid("negative result");
        return {};
      }
      return {0, nullptr};
    }
    case Expr::Binary: {
      LengthFold a = SubstituteLengthNode(*e.args[0], lookup, source);
      if (HasThreadBail()) {
        return {};
      }
      LengthFold b = SubstituteLengthNode(*e.args[1], lookup, source);
      if (HasThreadBail()) {
        return {};
      }
      if (a.expr || b.expr) {
        auto lhs = a.expr ? std::move(a.expr)
                          : MakeLengthInt(a.value, e.args[0]->span);
        auto rhs = b.expr ? std::move(b.expr)
                          : MakeLengthInt(b.value, e.args[1]->span);
        return {1, MakeLengthBinary(e.text, std::move(lhs), std::move(rhs),
                                    e.span)};
      }
      return {EvalLengthBinary(a.value, b.value, e.text, invalid), nullptr};
    }
    default:
      return {1, MakeLengthName(e.text, e.span)};
  }
}

}  // namespace
PlaceholderScope::PlaceholderScope()
    : saved_(std::exchange(fold_placeholder, false)) {}
PlaceholderScope::~PlaceholderScope() { fold_placeholder = saved_; }
// c5 slice 7 (D484): a const argument of a generic type's instance (`Buf<u8,
// 4>`) is kept in the instance's args as a Named type spelled by its decimal
// value (no type name starts with a digit or '-'), so names, link names and
// lookups treat it like any other argument. The const parameter `name` in scope
// (a generic type's own fields or an instance's), if any.
const GenericParam* ConstParameter(const Program& program,
                                   std::string_view name) {
  const auto* params = ActiveTypeParameters(program);
  if (!params) {
    return nullptr;
  }
  for (const auto& p : *params) {
    if (p.const_type && p.name == name) {
      return &p;
    }
  }
  return nullptr;
}
std::optional<Wide> FindCheckedIntConstant(Program& program, Unit& unit,
                                           const std::string& name, Span span,
                                           const LocalNames* locals,
                                           const char* context,
                                           bool require_found) {
  Source* source_ptr = ActiveUnitSource(unit);
  if (!source_ptr) {
    return std::nullopt;
  }
  auto& source = *source_ptr;
  const auto root = name.substr(0, name.find('.'));
  if (locals && (*locals)(root)) {
    if (!require_found) {
      return std::nullopt;
    }
    RecordThreadStop(source, "E0102",
                     std::string(context) + " name const items; '" + root +
                         "' is a local binding",
                     span);
    return std::nullopt;
  }
  if (name.find('.') != std::string::npos) {
    bool parameter = false;
    EachNamedParameter(
        ActiveTypeParameters(program), root,
        [&](const GenericParam& p) { parameter = parameter || !p.const_type; });
    if (parameter) {
      if (!require_found) {
        return std::nullopt;
      }
      RecordThreadStop(
          source, "E0901",
          "an associated constant '" + name +
              "' as an array length in a generic body is not supported yet "
              "(lengths fold before instances); use a concrete type's "
              "constant, or a slice",
          span);
      return std::nullopt;
    }
  }
  Module* target = &unit.module;
  std::string member = name;
  if (auto selected = FindModuleMember(program, unit, name)) {
    target = selected->first;
    member = selected->second;
  } else if (name.find('.') != std::string::npos) {
    if (!LookupConstantOrAbort(unit.module, name)) {
      if (!require_found) {
        return std::nullopt;
      }
      RecordThreadStop(source, "E0110",
                       std::string("unknown module qualification in ") +
                           context + " '" + name + "'",
                       span);
      return std::nullopt;
    }
    // R4-11: a concrete conformance's `const S.N` is a module constant named
    // "S.N".
  }
  if (const Constant* found = LookupConstantOrAbort(*target, member)) {
    const Constant& constant = *found;
    if (target != &unit.module && !constant.public_symbol) {
      RecordThreadStop(
          source,
          diagnostic_rules::with_subject(
              source, "E0111",
              "constant '" + name + "' is private to module " + target->name,
              span,
              PrivateDeclaration{target->name, constant.name, constant.span}));
      return std::nullopt;
    }
    RequireVisibleMember(program, unit, *target, member, name, span);
    if (HasThreadBail()) {
      return std::nullopt;
    }
    if (constant.poisoned) {
      RecordThreadPoisoned();
      return std::nullopt;
    }
    if (!constant.expr->constant) {
      RecordThreadStop(
          source, "E0102",
          std::string(context) + " constant '" + name +
              "' must be declared before use with an integer value",
          span);
      return std::nullopt;
    }
    if (!constant.type.integer()) {
      RecordThreadStop(source, "E0102",
                       std::string(context) + " constant '" + name +
                           "' must have an integer type",
                       span);
      return std::nullopt;
    }
    for (const auto& u : program.units) {
      if (&u->module == target && u->source) {
        annotations::DeprecationInfo info;
        if (annotations::ParseLeadingDeprecation(u->source->m_Text,
                                                 constant.span.m_Start,
                                                 constant.span.m_End, info)) {
          EmitDeprecationWarning(program, unit, source, span, constant.name,
                                 info, &constant);
        }
        break;
      }
    }
    return *constant.expr->constant;
  }
  if (require_found) {
    RecordThreadStop(
        source, MissingName(source, diagnostic_rules::unknown_constant, name,
                            span,
                            "unknown constant '" + name + "' in " + context,
                            "resolve-constant"));
  }
  return std::nullopt;
}
LengthFold FoldLengthNode(Program& program, Unit& unit, const Expr& e,
                          const LocalNames* locals) {
  Source* source_ptr = ActiveUnitSource(unit);
  if (!source_ptr) {
    return {};
  }
  auto& source = *source_ptr;
  auto invalid = [&](const std::string& what) {
    RecordThreadStop(source, "E0501", "invalid array length arithmetic: " + what,
                     e.span);
  };
  const Wide limit = (Wide{1} << 64) - 1;
  switch (e.kind) {
    case Expr::Integer: {
      if (e.literal == Expr::Literal::Text ||
          e.literal == Expr::Literal::Bytes ||
          e.literal == Expr::Literal::CText ||
          e.literal == Expr::Literal::WText ||
          e.literal == Expr::Literal::DirEntries) {
        RecordThreadStop(
            source, "E0102",
            "an array length must be an integer, not a string literal", e.span);
        return {};
      }
      // HX1.4: a char / byte literal is not a count (its scalar was folded as
      // the length).
      if (e.literal == Expr::Literal::Char ||
          e.literal == Expr::Literal::Byte) {
        RecordThreadStop(
            source, "E0102",
            "an array length must be an integer, not a character literal",
            e.span);
        return {};
      }
      const auto& text = e.text;
      unsigned base = 10;
      size_t at = 0;
      if (text.starts_with("0x") || text.starts_with("0b")) {
        base = text[1] == 'x' ? 16 : 2;
        at = 2;
      }
      if (at == text.size()) {
        RecordThreadStop(source, "E0003", "integer literal requires digits",
                         e.span);
        return {};
      }
      Wide value = 0;
      bool previous_digit = false;
      for (; at < text.size(); ++at) {
        const char c = text[at];
        if (c == '_') {
          if (!previous_digit || at + 1 == text.size()) {
            RecordThreadStop(source, "E0003",
                             "numeric separators must occur between digits",
                             e.span);
            return {};
          }
          previous_digit = false;
          continue;
        }
        const unsigned digit =
            c >= '0' && c <= '9'   ? static_cast<unsigned>(c - '0')
            : c >= 'a' && c <= 'f' ? static_cast<unsigned>(c - 'a' + 10)
            : c >= 'A' && c <= 'F' ? static_cast<unsigned>(c - 'A' + 10)
                                   : 99;
        if (digit >= base) {
          RecordThreadStop(source, "E0003", "invalid array length literal",
                           e.span);
          return {};
        }
        value = value * base + digit;
        if (value > limit) {
          invalid("literal exceeds 2^64 - 1");
          return {};
        }
        previous_digit = true;
      }
      return {value, nullptr};
    }
    case Expr::Name: {
      if (const auto* p = ConstParameter(program, e.text)) {
        // D484: an instance's const argument; the template's own field check (a
        // parametric leaf) folds a placeholder 1 so `T[N]` checks its element
        // type once.
        if (!IsConstArgument(p->type)) {
          fold_placeholder = true;
          return {1, MakeLengthName(p->name, e.span)};
        }
        const Wide value = const_argument_value(p->type);
        if (value < 0) {
          invalid("const parameter '" + e.text + "' is negative");
          return {};
        }
        return {value, nullptr};
      }
      const auto found = FindCheckedIntConstant(program, unit, e.text, e.span,
                                                locals, "array length", true);
      if (HasThreadBail() || !found) {
        return {};
      }
      const Wide value = *found;
      if (value < 0) {
        invalid("constant '" + e.text + "' is negative");
        return {};
      }
      return {value, nullptr};
    }
    case Expr::Unary:
      if (e.text == "-") {
        const bool outer = std::exchange(fold_placeholder, false);
        LengthFold child = FoldLengthNode(program, unit, *e.args[0], locals);
        const bool parametric = fold_placeholder;
        fold_placeholder = outer || parametric;
        if (HasThreadBail()) {
          return {};
        }
        if (child.expr) {
          return {0, MakeLengthUnary("-", std::move(child.expr), e.span)};
        }
        if (child.value != 0 && !parametric) {
          invalid("negative result");
          return {};
        }
        return {0, nullptr};
      }
      break;
    case Expr::Binary: {
      const auto& op = e.text;
      if (op != "+" && op != "-" && op != "*" && op != "/") {
        break;
      }
      const bool outer = std::exchange(fold_placeholder, false);
      LengthFold a = FoldLengthNode(program, unit, *e.args[0], locals);
      if (HasThreadBail()) {
        fold_placeholder = outer;
        return {};
      }
      LengthFold b = FoldLengthNode(program, unit, *e.args[1], locals);
      const bool parametric = fold_placeholder;
      fold_placeholder = outer || parametric;
      if (HasThreadBail()) {
        return {};
      }
      if (a.expr || b.expr) {
        auto lhs = a.expr ? std::move(a.expr)
                          : MakeLengthInt(a.value, e.args[0]->span);
        auto rhs = b.expr ? std::move(b.expr)
                          : MakeLengthInt(b.value, e.args[1]->span);
        return {1,
                MakeLengthBinary(op, std::move(lhs), std::move(rhs), e.span)};
      }
      if (parametric) {
        return {1, nullptr};
      }
      return {EvalLengthBinary(a.value, b.value, op, invalid), nullptr};
    }
    case Expr::Call:
      if (const auto query = LayoutQueryName(program, unit, e)) {
        // D671: struct fields and signatures resolve in these phases, so no
        // layout yet.
        if (program.checking_phase == Program::phase_constants ||
            program.checking_phase == Program::phase_signatures) {
          RecordThreadStop(
              source, "E0901",
              "memory::" + *query +
                  " in a struct field or signature array length is not "
                  "implemented (fields resolve before layouts); use it in a "
                  "body or a const item",
              e.span);
          return {};
        }
        if (const auto* code = BuiltinArgumentError(e, 1)) {
          RecordThreadStop(source, code,
                           "memory::" + *query + " takes one type argument",
                           e.span);
          return {};
        }
        const Type t = ResolveType(program, unit, (*e.type_args)[0].type,
                                   (*e.type_args)[0].span, locals);
        if (HasThreadBail()) {
          return {};
        }
        if (*query == "offset_of") {
          const uint64_t offset = OffsetPath(program, unit, t, e);
          if (HasThreadBail()) {
            return {};
          }
          return {Wide(offset), nullptr};
        }
        if (!e.args.empty()) {
          RecordThreadStop(source, "E0127",
                           "memory::" + *query + "<T>() takes no arguments",
                           e.span);
          return {};
        }
        lowering::IrTypes types;
        std::set<std::string> open;
        const auto laid = CheckedIrShape(types, program, t, open);
        if (!laid) {
          RecordThreadStop(source, "E0102",
                           "memory::" + *query + "<" +
                               display_diagnostic_type(program, t) +
                               ">() is not a constant here (a sized, concrete "
                               "type is needed)",
                           e.span);
          return {};
        }
        return {Wide(*query == "size_of" ? types.alloc_size(*laid)
                                         : types.alignment(*laid)),
                nullptr};
      }
      if (const Function* f = ReadyConstFn(program, unit, e.text)) {
        if (const auto info = FindDeprecation(f->annotations)) {
          EmitDeprecationWarning(program, unit, source, e.span, f->name, *info,
                                 f);
        }
        // L-7 slice 3: a const fn whose body is checked runs here (body-local
        // types).
        if (e.args.size() != f->parameters.size()) {
          RecordThreadStop(source, "E0102",
                           "const fn '" + f->name + "' takes " +
                               std::to_string(f->parameters.size()) +
                               " arguments",
                           e.span);
          return {};
        }
        std::vector<Wide> values;
        values.reserve(e.args.size());
        for (const auto& arg : e.args) {
          LengthFold folded = FoldLengthNode(program, unit, *arg, locals);
          if (HasThreadBail()) {
            return {};
          }
          if (folded.expr) {
            RecordThreadStop(
                source, "E0901",
                "const fn calls in array lengths cannot depend on a const "
                "generic parameter yet",
                arg->span);
            return {};
          }
          values.push_back(folded.value);
        }
        // L-7 slice 6 review: a generic const fn (`u8[stride_of<T>()]`) runs
        // per instance with the same template-keyed resolver and hooks as const
        // items.
        std::vector<Type> type_args;
        const size_t written = e.type_args ? e.type_args->size() : 0;
        if (written != f->generics.size()) {
          RecordThreadStop(source, "E0102",
                           "const fn '" + f->name + "' takes " +
                               std::to_string(f->generics.size()) +
                               " type argument" +
                               (f->generics.size() == 1 ? "" : "s") + ", got " +
                               std::to_string(written),
                           e.span);
          return {};
        }
        for (size_t i = 0; i < written; ++i) {
          const auto& arg = (*e.type_args)[i];
          if (arg.value) {
            RecordThreadStop(
                source, "E0102",
                "const fn '" + f->name + "' takes types, not values", arg.span);
            return {};
          }
          auto resolved = ResolveType(program, unit, arg.type, arg.span, locals);
          if (HasThreadBail()) {
            return {};
          }
          type_args.push_back(std::move(resolved));
        }
        lowering::IrTypes types;
        const auto hooks = ConstGenericsOf(program, types, unit.module.name);
        const auto outcome = const_eval::call(
            *f, values,
            [&](const Expr& call) {
              return const_callee_of(program, call, false);
            },
            &hooks, std::move(type_args));
        if (!outcome.value) {
          RecordThreadStop(source, "E0835", "array length: " + outcome.error,
                           e.span);
          return {};
        }
        return {*outcome.value, nullptr};
      }
      [[fallthrough]];
    case Expr::MethodCall:
      RecordThreadStop(
          source, "E0901",
          "array lengths call only a `const fn` whose body is checked "
          "(a body-local "
          "type); this call cannot run at compile time",
          e.span);
      return {};
    default:
      break;
  }
  RecordThreadStop(
      source, "E0102",
      "array length must be a constant expression of integer literals, "
      "const names and "
      "+ - * /",
      e.span);
  return {};
}
Wide FoldLengthValue(Program& program, Unit& unit, const Expr& e,
                     const LocalNames* locals) {
  return FoldLengthNode(program, unit, e, locals).value;
}
uint64_t FoldLength(Program& program, Unit& unit, const Expr& e,
                    const LocalNames* locals) {
  const PlaceholderScope placeholder_scope;
  const Wide value = FoldLengthValue(program, unit, e, locals);
  if (HasThreadBail()) {
    return 0;
  }
  // Representation bound: lowering indexes and counts elements in i64.
  if (value > Wide{INT64_MAX}) {
    if (Source* err_src = ActiveUnitSource(unit)) {
      RecordThreadStop(
          *err_src, "E0002",
          "array length exceeds 2^63 - 1 elements (64-bit signed index)",
          e.span);
    }
    return 0;
  }
  return static_cast<uint64_t>(value);
}
Type ResolveArrayType(Program& program, Unit& unit, Type element,
                      const Expr& length_expr, const LocalNames* locals) {
  const PlaceholderScope placeholder_scope;
  LengthFold folded = [&] {
    AstArenaPauseGuard pause;
    return FoldLengthNode(program, unit, length_expr, locals);
  }();
  if (HasThreadBail()) {
    return Type{};
  }
  if (folded.expr) {
    std::shared_ptr<const Expr> shared_expr =
        to_shared_expr(std::move(folded.expr));
    Type made =
        Type::array(std::move(element), 1, canonical_length_text(*shared_expr));
    made.length_expr = std::move(shared_expr);
    return made;
  }
  if (folded.value > Wide{INT64_MAX}) {
    if (Source* err_src = ActiveUnitSource(unit)) {
      RecordThreadStop(
          *err_src, "E0002",
          "array length exceeds 2^63 - 1 elements (64-bit signed index)",
          length_expr.span);
    }
    return Type{};
  }
  return Type::array(std::move(element), static_cast<uint64_t>(folded.value));
}
Wide const_argument_value(const Type& t) {
  const std::string text = t.name.str();
  const bool negative = text[0] == '-';
  Wide value = 0;
  for (size_t i = negative ? 1 : 0; i < text.size(); ++i) {
    value = value * 10 + (text[i] - '0');
  }
  return negative ? -value : value;
}
std::string const_argument_text(Wide value) {
  const bool negative = value < 0;
  if (negative) {
    value = -value;
  }
  std::string digits;
  do {
    digits.insert(digits.begin(),
                  static_cast<char>('0' + static_cast<int>(value % 10)));
    value /= 10;
  } while (value != 0);
  return negative ? "-" + digits : digits;
}
std::string canonical_length_text(const Expr& expr) {
  switch (expr.kind) {
    case Expr::Integer:
      return expr.constant ? const_argument_text(*expr.constant) : expr.text;
    case Expr::Name:
      return expr.text;
    case Expr::Unary:
      return "(" + expr.text + canonical_length_text(*expr.args[0]) + ")";
    case Expr::Binary:
      return "(" + canonical_length_text(*expr.args[0]) + " " + expr.text +
             " " + canonical_length_text(*expr.args[1]) + ")";
    default:
      return expr.text;
  }
}
Type rebuild_array_type(Type element, const Type& template_array) {
  if (!template_array.length_expr) {
    return Type::array(std::move(element), template_array.length,
                       template_array.length_text);
  }
  Type made = Type::array(std::move(element), 1,
                          canonical_length_text(*template_array.length_expr));
  made.length_expr = template_array.length_expr;
  return made;
}
Type substitute_array_length(
    const Program& program, Type element, const Type& array_type,
    const std::function<const Type*(std::string_view)>& lookup, Source* source,
    Span span) {
  if (!array_type.length_expr) {
    return Type::array(std::move(element), array_type.length,
                       array_type.length_text);
  }
  Source* err_source =
      source ? source
             : (!program.units.empty() ? program.units[0]->source : nullptr);
  const Span use_span =
      (span.m_Start != 0 || span.m_End != 0) ? span : array_type.length_expr->span;
  LengthFold folded = [&] {
    AstArenaPauseGuard pause;
    return SubstituteLengthNode(*array_type.length_expr, lookup, err_source);
  }();
  if (HasThreadBail()) {
    return Type{};
  }
  if (folded.expr) {
    std::shared_ptr<const Expr> shared_expr =
        to_shared_expr(std::move(folded.expr));
    Type made =
        Type::array(std::move(element), 1, canonical_length_text(*shared_expr));
    made.length_expr = std::move(shared_expr);
    return made;
  }
  if (folded.value > Wide{INT64_MAX}) {
    const std::string msg =
        "array length exceeds 2^63 - 1 elements (64-bit signed index)";
    if (err_source) {
      RecordThreadStop(*err_source, "E0002", msg, use_span);
      return Type{};
    }
    std::fprintf(stderr, "internal error: %s\n", msg.c_str());
    std::fflush(stderr);
    std::abort();
  }
  return Type::array(std::move(element), static_cast<uint64_t>(folded.value));
}

}  // namespace Agni
