#include "sema/types/LengthFolding.hpp"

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
#include "sema/body/WorkerContext.hpp"
#include "sema/generics/ConstEvaluation.hpp"
#include "sema/generics/ParameterLookup.hpp"
#include "sema/LookupDiagnostics.hpp"
#include "sema/MemberLookup.hpp"
#include "sema/passes/Deprecation.hpp"
#include "sema/Substitution.hpp"
#include "sema/types/LayoutQueries.hpp"
#include "sema/types/Resolve.hpp"
#include "sema/Visibility.hpp"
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
  const Module* owner = &unit.m_Module;
  std::string member = name;
  if (const auto selected = FindModuleMember(program, unit, name)) {
    owner = selected->first;
    member = selected->second;
  }
  for (const auto& f : owner->m_Functions) {
    if (f.m_Name == member && f.m_ConstFn && f.m_ConstReady) {
      return &f;
    }
  }
  return nullptr;
}
E MakeLengthInt(Wide value, Span span) {
  auto out = MakeExpr();
  out->m_Kind = Expr::Kind::Integer;
  out->m_Span = span;
  out->m_Text = const_argument_text(value);
  out->m_Constant = value;
  return out;
}
E MakeLengthName(std::string name, Span span) {
  auto out = MakeExpr();
  out->m_Kind = Expr::Kind::Name;
  out->m_Span = span;
  out->m_Text = std::move(name);
  return out;
}
E MakeLengthUnary(std::string op, E inner, Span span) {
  auto out = MakeExpr();
  out->m_Kind = Expr::Kind::Unary;
  out->m_Span = span;
  out->m_Text = std::move(op);
  out->m_Args.push_back(std::move(inner));
  return out;
}
E MakeLengthBinary(std::string op, E lhs, E rhs, Span span) {
  auto out = MakeExpr();
  out->m_Kind = Expr::Kind::Binary;
  out->m_Span = span;
  out->m_Text = std::move(op);
  out->m_Args.push_back(std::move(lhs));
  out->m_Args.push_back(std::move(rhs));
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
      RecordThreadStop(*source, "E0501", msg, e.m_Span);
      return;
    }
    std::fprintf(stderr, "internal error: %s\n", msg.c_str());
    std::fflush(stderr);
    std::abort();
  };
  switch (e.m_Kind) {
    case Expr::Kind::Integer:
      return {*e.m_Constant, nullptr};
    case Expr::Kind::Name:
      if (const Type* bound = lookup(e.m_Text)) {
        if (IsConstArgument(*bound)) {
          const Wide value = const_argument_value(*bound);
          if (value < 0) {
            invalid("const parameter '" + e.m_Text + "' is negative");
            return {};
          }
          return {value, nullptr};
        }
        if (bound->m_Form == Type::Form::Parameter) {
          return {1, MakeLengthName(bound->m_Name.Str(), e.m_Span)};
        }
      }
      return {1, MakeLengthName(e.m_Text, e.m_Span)};
    case Expr::Kind::Unary: {
      LengthFold inner = SubstituteLengthNode(*e.m_Args[0], lookup, source);
      if (HasThreadBail()) {
        return {};
      }
      if (inner.expr) {
        return {0, MakeLengthUnary(e.m_Text, std::move(inner.expr), e.m_Span)};
      }
      if (inner.value != 0) {
        invalid("negative result");
        return {};
      }
      return {0, nullptr};
    }
    case Expr::Kind::Binary: {
      LengthFold a = SubstituteLengthNode(*e.m_Args[0], lookup, source);
      if (HasThreadBail()) {
        return {};
      }
      LengthFold b = SubstituteLengthNode(*e.m_Args[1], lookup, source);
      if (HasThreadBail()) {
        return {};
      }
      if (a.expr || b.expr) {
        auto lhs = a.expr ? std::move(a.expr)
                          : MakeLengthInt(a.value, e.m_Args[0]->m_Span);
        auto rhs = b.expr ? std::move(b.expr)
                          : MakeLengthInt(b.value, e.m_Args[1]->m_Span);
        return {1, MakeLengthBinary(e.m_Text, std::move(lhs), std::move(rhs),
                                    e.m_Span)};
      }
      return {EvalLengthBinary(a.value, b.value, e.m_Text, invalid), nullptr};
    }
    default:
      return {1, MakeLengthName(e.m_Text, e.m_Span)};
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
    if (p.m_ConstType && p.m_Name == name) {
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
        [&](const GenericParam& p) { parameter = parameter || !p.m_ConstType; });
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
  Module* target = &unit.m_Module;
  std::string member = name;
  if (auto selected = FindModuleMember(program, unit, name)) {
    target = selected->first;
    member = selected->second;
  } else if (name.find('.') != std::string::npos) {
    if (!LookupConstantOrAbort(unit.m_Module, name)) {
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
    if (target != &unit.m_Module && !constant.m_PublicSymbol) {
      RecordThreadStop(
          source,
          diagnostic_rules::with_subject(
              source, "E0111",
              "constant '" + name + "' is private to module " + target->m_Name,
              span,
              PrivateDeclaration{target->m_Name, constant.m_Name, constant.m_Span}));
      return std::nullopt;
    }
    RequireVisibleMember(program, unit, *target, member, name, span);
    if (HasThreadBail()) {
      return std::nullopt;
    }
    if (constant.m_Poisoned) {
      RecordThreadPoisoned();
      return std::nullopt;
    }
    if (!constant.m_Expr->m_Constant) {
      RecordThreadStop(
          source, "E0102",
          std::string(context) + " constant '" + name +
              "' must be declared before use with an integer value",
          span);
      return std::nullopt;
    }
    if (!constant.m_Type.Integer()) {
      RecordThreadStop(source, "E0102",
                       std::string(context) + " constant '" + name +
                           "' must have an integer type",
                       span);
      return std::nullopt;
    }
    for (const auto& u : program.m_Units) {
      if (&u->m_Module == target && u->m_Source) {
        Annotations::DeprecationInfo info;
        if (Annotations::ParseLeadingDeprecation(u->m_Source->m_Text,
                                                 constant.m_Span.m_Start,
                                                 constant.m_Span.m_End, info)) {
          EmitDeprecationWarning(program, unit, source, span, constant.m_Name,
                                 info, &constant);
        }
        break;
      }
    }
    return *constant.m_Expr->m_Constant;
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
                     e.m_Span);
  };
  const Wide limit = (Wide{1} << 64) - 1;
  switch (e.m_Kind) {
    case Expr::Kind::Integer: {
      if (e.m_Literal == Expr::Literal::Text ||
          e.m_Literal == Expr::Literal::Bytes ||
          e.m_Literal == Expr::Literal::CText ||
          e.m_Literal == Expr::Literal::WText ||
          e.m_Literal == Expr::Literal::DirEntries) {
        RecordThreadStop(
            source, "E0102",
            "an array length must be an integer, not a string literal", e.m_Span);
        return {};
      }
      // HX1.4: a char / byte literal is not a count (its scalar was folded as
      // the length).
      if (e.m_Literal == Expr::Literal::Char ||
          e.m_Literal == Expr::Literal::Byte) {
        RecordThreadStop(
            source, "E0102",
            "an array length must be an integer, not a character literal",
            e.m_Span);
        return {};
      }
      const auto& text = e.m_Text;
      unsigned base = 10;
      size_t at = 0;
      if (text.starts_with("0x") || text.starts_with("0b")) {
        base = text[1] == 'x' ? 16 : 2;
        at = 2;
      }
      if (at == text.size()) {
        RecordThreadStop(source, "E0003", "integer literal requires digits",
                         e.m_Span);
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
                             e.m_Span);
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
                           e.m_Span);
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
    case Expr::Kind::Name: {
      if (const auto* p = ConstParameter(program, e.m_Text)) {
        // D484: an instance's const argument; the template's own field check (a
        // parametric leaf) folds a placeholder 1 so `T[N]` checks its element
        // type once.
        if (!IsConstArgument(p->m_Type)) {
          fold_placeholder = true;
          return {1, MakeLengthName(p->m_Name, e.m_Span)};
        }
        const Wide value = const_argument_value(p->m_Type);
        if (value < 0) {
          invalid("const parameter '" + e.m_Text + "' is negative");
          return {};
        }
        return {value, nullptr};
      }
      const auto found = FindCheckedIntConstant(program, unit, e.m_Text, e.m_Span,
                                                locals, "array length", true);
      if (HasThreadBail() || !found) {
        return {};
      }
      const Wide value = *found;
      if (value < 0) {
        invalid("constant '" + e.m_Text + "' is negative");
        return {};
      }
      return {value, nullptr};
    }
    case Expr::Kind::Unary:
      if (e.m_Text == "-") {
        const bool outer = std::exchange(fold_placeholder, false);
        LengthFold child = FoldLengthNode(program, unit, *e.m_Args[0], locals);
        const bool parametric = fold_placeholder;
        fold_placeholder = outer || parametric;
        if (HasThreadBail()) {
          return {};
        }
        if (child.expr) {
          return {0, MakeLengthUnary("-", std::move(child.expr), e.m_Span)};
        }
        if (child.value != 0 && !parametric) {
          invalid("negative result");
          return {};
        }
        return {0, nullptr};
      }
      break;
    case Expr::Kind::Binary: {
      const auto& op = e.m_Text;
      if (op != "+" && op != "-" && op != "*" && op != "/") {
        break;
      }
      const bool outer = std::exchange(fold_placeholder, false);
      LengthFold a = FoldLengthNode(program, unit, *e.m_Args[0], locals);
      if (HasThreadBail()) {
        fold_placeholder = outer;
        return {};
      }
      LengthFold b = FoldLengthNode(program, unit, *e.m_Args[1], locals);
      const bool parametric = fold_placeholder;
      fold_placeholder = outer || parametric;
      if (HasThreadBail()) {
        return {};
      }
      if (a.expr || b.expr) {
        auto lhs = a.expr ? std::move(a.expr)
                          : MakeLengthInt(a.value, e.m_Args[0]->m_Span);
        auto rhs = b.expr ? std::move(b.expr)
                          : MakeLengthInt(b.value, e.m_Args[1]->m_Span);
        return {1,
                MakeLengthBinary(op, std::move(lhs), std::move(rhs), e.m_Span)};
      }
      if (parametric) {
        return {1, nullptr};
      }
      return {EvalLengthBinary(a.value, b.value, op, invalid), nullptr};
    }
    case Expr::Kind::Call:
      if (const auto query = LayoutQueryName(program, unit, e)) {
        // D671: struct fields and signatures resolve in these phases, so no
        // layout yet.
        if (program.m_CheckingPhase == Program::k_PhaseConstants ||
            program.m_CheckingPhase == Program::k_PhaseSignatures) {
          RecordThreadStop(
              source, "E0901",
              "memory::" + *query +
                  " in a struct field or signature array length is not "
                  "implemented (fields resolve before layouts); use it in a "
                  "body or a const item",
              e.m_Span);
          return {};
        }
        if (const auto* code = BuiltinArgumentError(e, 1)) {
          RecordThreadStop(source, code,
                           "memory::" + *query + " takes one type argument",
                           e.m_Span);
          return {};
        }
        const Type t = ResolveType(program, unit, (*e.m_TypeArgs)[0].m_Type,
                                   (*e.m_TypeArgs)[0].m_Span, locals);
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
        if (!e.m_Args.empty()) {
          RecordThreadStop(source, "E0127",
                           "memory::" + *query + "<T>() takes no arguments",
                           e.m_Span);
          return {};
        }
        lowering::IrTypes types;
        std::set<std::string> open;
        const auto laid = CheckedIrShape(types, program, t, open);
        if (!laid) {
          RecordThreadStop(source, "E0102",
                           "memory::" + *query + "<" +
                               DisplayDiagnosticType(program, t) +
                               ">() is not a constant here (a sized, concrete "
                               "type is needed)",
                           e.m_Span);
          return {};
        }
        return {Wide(*query == "size_of" ? types.alloc_size(*laid)
                                         : types.alignment(*laid)),
                nullptr};
      }
      if (const Function* f = ReadyConstFn(program, unit, e.m_Text)) {
        if (const auto info = FindDeprecation(f->m_Annotations)) {
          EmitDeprecationWarning(program, unit, source, e.m_Span, f->m_Name, *info,
                                 f);
        }
        // L-7 slice 3: a const fn whose body is checked runs here (body-local
        // types).
        if (e.m_Args.size() != f->m_Parameters.size()) {
          RecordThreadStop(source, "E0102",
                           "const fn '" + f->m_Name + "' takes " +
                               std::to_string(f->m_Parameters.size()) +
                               " arguments",
                           e.m_Span);
          return {};
        }
        std::vector<Wide> values;
        values.reserve(e.m_Args.size());
        for (const auto& arg : e.m_Args) {
          LengthFold folded = FoldLengthNode(program, unit, *arg, locals);
          if (HasThreadBail()) {
            return {};
          }
          if (folded.expr) {
            RecordThreadStop(
                source, "E0901",
                "const fn calls in array lengths cannot depend on a const "
                "generic parameter yet",
                arg->m_Span);
            return {};
          }
          values.push_back(folded.value);
        }
        // L-7 slice 6 review: a generic const fn (`u8[stride_of<T>()]`) runs
        // per instance with the same template-keyed resolver and hooks as const
        // items.
        std::vector<Type> type_args;
        const size_t written = e.m_TypeArgs ? e.m_TypeArgs->size() : 0;
        if (written != f->m_Generics.size()) {
          RecordThreadStop(source, "E0102",
                           "const fn '" + f->m_Name + "' takes " +
                               std::to_string(f->m_Generics.size()) +
                               " type argument" +
                               (f->m_Generics.size() == 1 ? "" : "s") + ", got " +
                               std::to_string(written),
                           e.m_Span);
          return {};
        }
        for (size_t i = 0; i < written; ++i) {
          const auto& arg = (*e.m_TypeArgs)[i];
          if (arg.m_Value) {
            RecordThreadStop(
                source, "E0102",
                "const fn '" + f->m_Name + "' takes types, not values", arg.m_Span);
            return {};
          }
          auto resolved = ResolveType(program, unit, arg.m_Type, arg.m_Span, locals);
          if (HasThreadBail()) {
            return {};
          }
          type_args.push_back(std::move(resolved));
        }
        lowering::IrTypes types;
        const auto hooks = ConstGenericsOf(program, types, unit.m_Module.m_Name);
        const auto outcome = const_eval::call(
            *f, values,
            [&](const Expr& call) {
              return const_callee_of(program, call, false);
            },
            &hooks, std::move(type_args));
        if (!outcome.value) {
          RecordThreadStop(source, "E0835", "array length: " + outcome.error,
                           e.m_Span);
          return {};
        }
        return {*outcome.value, nullptr};
      }
      [[fallthrough]];
    case Expr::Kind::MethodCall:
      RecordThreadStop(
          source, "E0901",
          "array lengths call only a `const fn` whose body is checked "
          "(a body-local "
          "type); this call cannot run at compile time",
          e.m_Span);
      return {};
    default:
      break;
  }
  RecordThreadStop(
      source, "E0102",
      "array length must be a constant expression of integer literals, "
      "const names and "
      "+ - * /",
      e.m_Span);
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
          e.m_Span);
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
        ToSharedExpr(std::move(folded.expr));
    Type made =
        Type::Array(std::move(element), 1, canonical_length_text(*shared_expr));
    made.m_LengthExpr = std::move(shared_expr);
    return made;
  }
  if (folded.value > Wide{INT64_MAX}) {
    if (Source* err_src = ActiveUnitSource(unit)) {
      RecordThreadStop(
          *err_src, "E0002",
          "array length exceeds 2^63 - 1 elements (64-bit signed index)",
          length_expr.m_Span);
    }
    return Type{};
  }
  return Type::Array(std::move(element), static_cast<uint64_t>(folded.value));
}
Wide const_argument_value(const Type& t) {
  const std::string text = t.m_Name.Str();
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
  switch (expr.m_Kind) {
    case Expr::Kind::Integer:
      return expr.m_Constant ? const_argument_text(*expr.m_Constant) : expr.m_Text;
    case Expr::Kind::Name:
      return expr.m_Text;
    case Expr::Kind::Unary:
      return "(" + expr.m_Text + canonical_length_text(*expr.m_Args[0]) + ")";
    case Expr::Kind::Binary:
      return "(" + canonical_length_text(*expr.m_Args[0]) + " " + expr.m_Text +
             " " + canonical_length_text(*expr.m_Args[1]) + ")";
    default:
      return expr.m_Text;
  }
}
Type rebuild_array_type(Type element, const Type& template_array) {
  if (!template_array.m_LengthExpr) {
    return Type::Array(std::move(element), template_array.m_Length,
                       template_array.m_LengthText);
  }
  Type made = Type::Array(std::move(element), 1,
                          canonical_length_text(*template_array.m_LengthExpr));
  made.m_LengthExpr = template_array.m_LengthExpr;
  return made;
}
Type substitute_array_length(
    const Program& program, Type element, const Type& array_type,
    const std::function<const Type*(std::string_view)>& lookup, Source* source,
    Span span) {
  if (!array_type.m_LengthExpr) {
    return Type::Array(std::move(element), array_type.m_Length,
                       array_type.m_LengthText);
  }
  Source* err_source =
      source ? source
             : (!program.m_Units.empty() ? program.m_Units[0]->m_Source : nullptr);
  const Span use_span =
      (span.m_Start != 0 || span.m_End != 0) ? span : array_type.m_LengthExpr->m_Span;
  LengthFold folded = [&] {
    AstArenaPauseGuard pause;
    return SubstituteLengthNode(*array_type.m_LengthExpr, lookup, err_source);
  }();
  if (HasThreadBail()) {
    return Type{};
  }
  if (folded.expr) {
    std::shared_ptr<const Expr> shared_expr =
        ToSharedExpr(std::move(folded.expr));
    Type made =
        Type::Array(std::move(element), 1, canonical_length_text(*shared_expr));
    made.m_LengthExpr = std::move(shared_expr);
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
  return Type::Array(std::move(element), static_cast<uint64_t>(folded.value));
}

}  // namespace Agni
