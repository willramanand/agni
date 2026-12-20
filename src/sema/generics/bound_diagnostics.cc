#include "sema/generics/bound_diagnostics.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostic_rules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Interface.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/generics/marker_bounds.h"
#include "sema/generics/plain_bounds.h"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni {

namespace {
// D555: a StringView may view borrowed bytes (`utf8::view`), so it is a
// borrowed type like `Slice<u8>` (spec section 6 `ref struct` storage rule):
// locals, parameters and returns only, never a struct / enum field, `own`
// payload or array element. The borrow engine still sees StringView as a plain
// value; the storage ban is what keeps a borrowed view from escaping.
// `stores_borrow` lives in model/borrow_traits.h (D665 instance check shares
// it). DF.3a (D122): E0213 text for a borrowed argument bound to a plain `T`
// (hint: `<ref T>`).
std::string BorrowedArgumentMessage(const Program& program,
                                    const GenericParam& p, const Type& argument,
                                    std::string_view owner) {
  std::string message =
      "generic type arguments cannot be borrowed references: type ";
  message += display_diagnostic_type(program, argument);
  message += " borrows, but '";
  message += p.name;
  message += "' in '";
  message += owner;
  message += "' does not admit borrowed types (declare `<ref ";
  message += p.name;
  message += ">`)";
  return message;
}
}  // namespace
// The instance may have been requested in another module, or through a type
// alias. Resolve the actual parameter list by identity, never by matching the
// type name.
const Unit* BoundOwner(const Program& program,
                       const std::vector<GenericParam>& parameters) {
  const auto owns = [&](const auto& decl) {
    return &decl.generics == &parameters;
  };
  for (const auto& unit : program.units) {
    const auto& module = unit->module;
    if (std::ranges::any_of(module.structures, owns) ||
        std::ranges::any_of(module.enumerations, owns) ||
        std::ranges::any_of(module.aliases, owns)) {
      return unit.get();
    }
  }
  return nullptr;
}
void RejectBorrowedArgument(
    const Program& program, Source& source, Span span,
    const GenericParam& parameter, const Type& argument, std::string_view name,
    const Unit* owner, bool call, std::optional<Span> input) {
  auto diagnostic = diagnostic_rules::error(
      source,
      call ? diagnostic_rules::borrowed_call : diagnostic_rules::borrowed_type,
      span, BorrowedArgumentMessage(program, parameter, argument, name),
      call ? "call" : "instantiate-type",
      "Pass owned data or review the entire borrowing design. A struct that "
      "stores borrowed "
      "fields must be a ref struct, and a returned borrow needs a source.");
  auto& origins = diagnostic.m_Facts->m_Origin;
  if (owner && parameter.span.m_Start < parameter.span.m_End &&
      parameter.span.m_End <= owner->source->m_Text.size()) {
    origins.push_back({"contract", owner->source->Locate(parameter.span),
                       "'" + parameter.name +
                           "' excludes borrowed types here. Check result "
                           "storage before admitting borrows."});
  }
  if (input && input->m_Start < input->m_End && input->m_End <= source.m_Text.size()) {
    origins.push_back(
        {"argument", source.Locate(*input),
         "this argument corresponds to '" + parameter.name + "'"});
  }
  RecordThreadStop(source, std::move(diagnostic));
}
// R4-10 (D1010): why `t` does not copy, naming the first failing part ("" when
// it copies or no part explains it). Mirrors copy eligibility (spec 9): linear,
// owners, `&mut`, a destructor, an unbounded parameter, then fields / payloads
// in order. Depth-capped (a by-value cycle is a layout error reported
// elsewhere).
std::string CopyReason(const Program& program, const Type& t, int depth) {
  if (depth > 32 || t.copyable()) {
    return {};
  }
  const auto shown = "`" + display_diagnostic_type(program, t) + "`";
  const auto part = [&](const Type& inner) {
    auto why = CopyReason(program, inner, depth + 1);
    return why.empty() ? "`" + display_diagnostic_type(program, inner) +
                             "` does not copy"
                       : why;
  };
  switch (t.form) {
    case Type::Owner:
      return shown + " is an owner (it moves)";
    case Type::MutableReference:
      return shown + " is an exclusive reference";
    case Type::Parameter:
      return shown + " has no `" + display_diagnostic_type(program, t) +
             ": Copy` bound";
    case Type::Array:
    case Type::Optional:
      return t.element ? "its element " + part(*t.element) : std::string();
    case Type::Result:
      return t.element && !t.element->copyable()
                 ? "its value " + part(*t.element)
             : t.error ? "its error " + part(*t.error)
                       : std::string();
    default:
      break;
  }
  if (t.form != Type::Named) {
    return {};
  }
  if (t.traits && t.traits->linear) {
    return shown + " is linear";
  }
  const std::vector<Field>* fields = nullptr;
  if (auto s = program.structures->find(t.name);
      s != program.structures->end()) {
    const auto* root =
        s->second->instance_of ? s->second->instance_of : s->second;
    if (root->not_copy) {
      const std::string at =
          LocateDeclSpan(program, root->module_name, root->not_copy_span);
      return shown + " opted out of Copy" +
             (at.empty() ? std::string() : " at " + at);
    }
    if (program.strict_capability_promises && root->public_symbol &&
        !root->tuple && !root->promised_copy && !root->promised_plain) {
      return shown + " is a public type without `impl Copy`";
    }
    if (s->second->has_destructor()) {
      return shown + " has a destructor";
    }
    fields = &s->second->fields;
  }
  if (fields) {
    for (const auto& field : *fields) {
      if (!field.type.copyable()) {
        return "field `" + field.name + ": " +
               display_diagnostic_type(program, field.type) +
               "`: " + part(field.type);
      }
    }
  }
  if (auto e = program.enumerations->find(t.name);
      e != program.enumerations->end()) {
    const auto* root =
        e->second->instance_of ? e->second->instance_of : e->second;
    if (root->not_copy) {
      const std::string at =
          LocateDeclSpan(program, root->module_name, root->not_copy_span);
      return shown + " opted out of Copy" +
             (at.empty() ? std::string() : " at " + at);
    }
    if (program.strict_capability_promises && root->public_symbol &&
        !root->promised_copy && !root->promised_plain) {
      return shown + " is a public type without `impl Copy`";
    }
    if (e->second->has_destructor()) {
      return shown + " has a destructor";
    }
    for (const auto& variant : e->second->variants) {
      for (const auto& field : variant.fields) {
        if (!field.type.copyable()) {
          return "variant `" + variant.name + "` payload `" +
                 display_diagnostic_type(program, field.type) +
                 "`: " + part(field.type);
        }
      }
    }
  }
  return {};
}
// The unmet-bound message tail for the builtin structural bounds (Copy, Plain,
// Share, Transfer).
std::string BoundFailureTail(const Program& program,
                             const std::string& bound_name,
                             const Type& argument) {
  if (bound_name == "Copy") {
    const auto why = CopyReason(program, argument);
    return why.empty() ? std::string() : ": " + why;
  }
  if (bound_name == "Plain") {
    return PlainFailureTail(program, argument);
  }
  if (bound_name == "Share" || bound_name == "Transfer") {
    return MarkerFailureTail(program, argument, bound_name == "Share");
  }
  if (bound_name == "ReloadSafe") {
    return MarkerFailureTail(program, argument, MarkerKind::kReloadSafe);
  }
  return {};
}
// SA.6: a `/// help: <text>` line in a function's doc block is its own
// unmet-bound hint
// ("; <text>"), so std says what to call instead without a checker name check
// (`fn Cell<T: Copy>.get`: "use `replace` or `into_inner`"). Empty when it has
// none. The checker sees no attached docs (doc tooling attaches them), so the
// `///` block is read from the source lines directly above the declaration.
std::string DeclaredBoundHelp(const Program& program, const Function& f) {
  constexpr std::string_view kTag = "/// help: ";
  for (const auto& unit : program.units) {
    const std::string_view text = unit->source->m_Text;
    for (const auto& declared : unit->module.functions) {
      if (declared.name != f.name || declared.span.m_Start != f.span.m_Start ||
          f.span.m_Start > text.size()) {
        continue;
      }
      size_t end = text.rfind('\n', f.span.m_Start == 0 ? 0 : f.span.m_Start - 1);
      while (end != std::string_view::npos && end > 0) {
        const size_t begin = text.rfind('\n', end - 1);
        const size_t from = begin == std::string_view::npos ? 0 : begin + 1;
        auto line = text.substr(from, end - from);
        line.remove_prefix(
            std::min(line.find_first_not_of(" \t"), line.size()));
        if (line.ends_with('\r')) {
          line.remove_suffix(1);
        }
        if (!line.starts_with("///")) {
          break;
        }
        if (line.starts_with(kTag)) {
          std::string hint = "; ";
          hint += line.substr(kTag.size());
          return hint;
        }
        end = begin;
      }
      return {};
    }
  }
  return {};
}
// R5c.1 X2 (history.md#collections-r5c): the E0414 tail for a nominal type that
// lacks an interface bound: how to declare it (Agni has no derive): "; add
// `struct P impl ops::Eq;` + `fn P.eq`". Empty for generic instances, built-in
// types and interfaces without requirements.
std::string MissingBoundHint(const Program& program, const Type& argument,
                             const Interface* interface) {
  if (!interface || interface->requirements.empty() ||
      argument.form != Type::Named || argument.args) {
    return {};
  }
  const char* keyword = nullptr;
  if (const auto found = program.structures->find(argument.name);
      found != program.structures->end() && !found->second->instance_of) {
    keyword = "struct ";
  } else if (program.enumerations->contains(argument.name)) {
    keyword = "enum ";
  }
  if (!keyword) {
    return {};
  }
  std::string type = argument.name;
  type = type.substr(type.rfind('.') + 1);
  std::string path = interface->module_name;
  path = path.substr(path.rfind('.') + 1);
  path += "::";
  path += interface->name;
  std::string method = interface->requirements[0].name;
  method = method.substr(method.rfind('.') + 1);
  std::string hint = "; add `";
  hint += keyword;
  hint += type;
  hint += " impl ";
  hint += path;
  hint += "` and `fn ";
  hint += type;
  hint += '.';
  hint += method;
  hint += "(..)`";
  return hint;
}

}  // namespace Agni
