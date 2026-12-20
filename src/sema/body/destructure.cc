#include "sema/body/destructure.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "analysis/Resolution.hpp"
#include "diagnostic_rules.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/linear_use.h"
#include "sema/body/local_types.h"
#include "sema/body/references.h"
#include "sema/types/facts.h"
#include "source/SourceFile.hpp"

namespace Agni {

// R4-4 (spec 6 destructuring): the pattern of a destructuring `let` against its
// value. Field privacy is checked by the `move $dN.f` bindings that follow.
void CheckDestructure(Program& program, Unit& unit, Source& s,
                      const BindingScopes& scopes, const Stmt& st) {
  const auto& pattern = *st.destructure;
  const bool by_ref = pattern.allow_ref && st.type.reference();
  const Type& target = by_ref ? *st.type.element : st.type;
  if (pattern.tuple) {
    const Structure* tup = TupleStructure(program, target);
    if (!tup) {
      RecordThreadStop(s, "E0102",
                       "tuple destructuring requires a tuple value, found " +
                           display_diagnostic_type(program, st.type),
                       st.expr->span);
      return;
    }
    const bool arity_ok = pattern.rest ? (tup->fields.size() >= pattern.arity)
                                       : (tup->fields.size() == pattern.arity);
    if (!arity_ok) {
      RecordThreadStop(s, "E0102",
                       "tuple destructuring pattern has " +
                           std::to_string(pattern.arity) +
                           (pattern.rest ? "+ elements" : " elements") +
                           ", but the tuple has " +
                           std::to_string(tup->fields.size()),
                       st.span);
      return;
    }
    std::vector<bool> listed(tup->fields.size(), false);
    for (const size_t idx : pattern.indices) {
      listed[idx] = true;
    }
    for (size_t i = 0; i < tup->fields.size() && !by_ref; ++i) {
      if (listed[i]) {
        continue;
      }
      const auto& field = tup->fields[i];
      const char* how = i < pattern.arity ? "`_`" : "`..`";
      if (field.type.contains_linear()) {
        RecordThreadStop(
            s, diagnostic_rules::make_diagnostic(
                   s, diagnostic_rules::linear_pattern, st.span,
                   std::string(how) + " cannot drop linear tuple element ." +
                       std::to_string(i) + "; bind it and consume it",
                   "destructure", "Bind and consume the linear element.", {},
                   {{"expression", st.expr->span,
                     "this tuple carries a linear value"}}));
        return;
      }
      if (field.type.contains_result()) {
        RecordThreadStop(s, "E0301",
                         std::string(how) + " cannot drop tuple element ." +
                             std::to_string(i) +
                             " holding a result; bind it and handle it",
                         st.span);
        return;
      }
    }
    return;
  }
  const auto found =
      target.form == Type::Named && target.traits && !target.traits->enumeration
          ? program.structures->find(target.name)
          : program.structures->end();
  if (found == program.structures->end() || found->second->tuple) {
    std::string message = "a destructuring `let` needs a struct value, found ";
    message += display_diagnostic_type(program, st.type);
    RecordThreadStop(s, "E0102", message, st.expr->span);
    return;
  }
  const Structure& structure = *found->second;
  if (!pattern.type.name.empty() && pattern.type.name != "void") {
    std::string_view written = pattern.type.name.str();
    if (const auto cut = written.find_last_of(":.");
        cut != std::string_view::npos) {
      written.remove_prefix(cut + 1);
    }
    bool same = written == structure.name;
    if (same && pattern.type.args) {
      const Type resolved =
          ResolveLocalType(program, unit, scopes, pattern.type, st.span);
      if (HasThreadBail()) {
        return;
      }
      same = resolved.name == target.name;
    }
    if (!same) {
      std::string message = "this pattern destructures '";
      message += pattern.type.name.str();
      message += "', but the value is ";
      message += display_diagnostic_type(program, st.type);
      RecordThreadStop(s, "E0102", message, st.span);
      return;
    }
  }
  const bool foreign = structure.module_name != unit.module.name;
  // Argument-linear instances (`Tag<Txn>` of a `<linear T>` parameter, D869)
  // count as linear too: `..` in a foreign module would otherwise end them
  // silently.
  if (!by_ref && foreign && (structure.linear || target.traits->linear_root)) {
    FailForeignDestructure(
        program, s, target,
        "a linear struct can be destructured only in its defining module",
        st.span);
    return;
  }
  if (!by_ref && foreign && structure.has_destructor()) {
    std::string message = "destructuring '";
    message += structure.name;
    message +=
        "' would skip its destructor; only its defining module may (move the "
        "whole value instead)";
    RecordThreadStop(s, "E0206", message, st.span);
    return;
  }
  std::vector<bool> listed(structure.fields.size(), false);
  for (size_t i = 0; i < pattern.fields.size(); ++i) {
    const auto field = std::ranges::find_if(
        structure.fields,
        [&](const Field& f) { return f.name == pattern.fields[i]; });
    if (field == structure.fields.end()) {
      std::string message = "struct '";
      message += structure.name;
      message += "' has no field '";
      message += pattern.fields[i];
      message += '\'';
      RecordThreadStop(s, "E0102", message, pattern.spans[i]);
      return;
    }
    const auto index = static_cast<size_t>(field - structure.fields.begin());
    if (listed[index]) {
      std::string message = "field '";
      message += pattern.fields[i];
      message += "' is listed twice";
      RecordThreadStop(s, "E0102", message, pattern.spans[i]);
      return;
    }
    listed[index] = true;
    if (pattern.names[i] != pattern.fields[i]) {
      if (const auto* owner =
              FindUnitByModule(program, structure.module_name)) {
        IndexLink(program, s, pattern.spans[i],
                  describe(*owner, structure, structure.fields[index]));
      }
    }
    if (!by_ref && pattern.names[i] == "_") {
      if (structure.fields[index].type.contains_linear()) {
        RecordThreadStop(
            s, diagnostic_rules::make_diagnostic(
                   s, diagnostic_rules::linear_pattern, pattern.spans[i],
                   "`_` cannot drop linear field '" +
                       structure.fields[index].name +
                       "'; bind it and consume it",
                   "destructure", "Bind and consume the linear field.",
                   structure.fields[index].name,
                   {{"expression", st.expr->span,
                     "this value contains the linear field"}}));
        return;
      }
      if (structure.fields[index].type.contains_result()) {
        RecordThreadStop(
            s, "E0301",
            "`_` cannot drop field '" + structure.fields[index].name +
                "' holding a result; bind it and handle it",
            pattern.spans[i]);
        return;
      }
    }
  }
  for (size_t i = 0; i < structure.fields.size(); ++i) {
    if (listed[i]) {
      continue;
    }
    const auto& field = structure.fields[i];
    if (!pattern.rest) {
      std::string message = "the pattern does not list field '";
      message += field.name;
      message += "' of '";
      message += structure.name;
      message += "'; bind it or end the pattern with `..`";
      RecordThreadStop(s, "E0102", message, st.span);
      return;
    }
    if (!by_ref && field.type.contains_linear()) {
      std::string message = "`..` cannot drop the linear field '";
      message += field.name;
      message += "'; bind it and consume it";
      RecordThreadStop(
          s, diagnostic_rules::make_diagnostic(
                 s, diagnostic_rules::linear_pattern, st.span,
                 std::move(message), "destructure",
                 "Bind and consume the linear field.", field.name,
                 {{"expression", st.expr->span,
                   "this value contains the linear field"}}));
      return;
    }
    if (!by_ref && field.type.contains_result()) {
      std::string message = "`..` cannot drop the field '";
      message += field.name;
      message += "' holding a result; bind it and handle it";
      RecordThreadStop(s, "E0301", message, st.span);
      return;
    }
  }
}

}  // namespace Agni
