#include "sema/body/closure_context.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>

#include "diagnostics/Recovery.hpp"
#include "model/Function.hpp"
#include "model/Type.hpp"
#include "sema/generics/parameters.h"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni {

bool ClosureNeedsInference(const Function& f) {
  if (!f.closure) {
    return false;
  }
  if (f.infer_closure_result ||
      (f.result.form == Type::Named && f.result.name.empty())) {
    return true;
  }
  return std::ranges::any_of(f.parameters, [](const Parameter& p) {
    return p.type.form == Type::Named && p.type.name.empty();
  });
}
ClosureContext ClosureContextOf(const Type* expected,
                                const Type* callback_result) {
  ClosureContext ctx;
  if (expected) {
    const Type* sig = nullptr;
    if (expected->fn_pointer() || expected->fn_interface()) {
      sig = expected;
    } else if ((expected->reference() || expected->form == Type::Owner) &&
               expected->element && expected->element->fn_interface()) {
      sig = expected->element.get();
    }
    if (sig && sig->params) {
      ctx.params = *sig->params;
      if (sig->element &&
          !(sig->element->form == Type::Named && sig->element->name.empty())) {
        ctx.result = *sig->element;
      }
    }
  }
  if (callback_result) {
    if (callback_result->signature_leaf() && callback_result->params) {
      if (!ctx.params) {
        ctx.params = *callback_result->params;
      }
      if (!ctx.result && callback_result->element &&
          !(callback_result->element->form == Type::Named &&
            callback_result->element->name.empty())) {
        ctx.result = *callback_result->element;
      }
    } else if (!ctx.result && !(callback_result->form == Type::Named &&
                                callback_result->name.empty())) {
      ctx.result = *callback_result;
    }
  }
  return ctx;
}
bool FillClosureContext(Source& s, const Function* current_function,
                        Function& f, const ClosureContext& ctx,
                        Span literal_span) {
  const size_t user_count = f.parameters.size();
  bool filled = false;
  const bool any_omitted =
      std::ranges::any_of(f.parameters, [](const Parameter& p) {
        return p.type.form == Type::Named && p.type.name.empty();
      });
  if (ctx.params && any_omitted) {
    if (ctx.params->size() != user_count) {
      RecordThreadStop(s, "E0102",
                       "closure takes " + std::to_string(user_count) +
                           " parameter" + (user_count == 1 ? "" : "s") +
                           ", expected " + std::to_string(ctx.params->size()),
                       literal_span);
      return false;
    }
    for (size_t i = 0; i < user_count; ++i) {
      auto& p = f.parameters[i];
      if (p.type.form == Type::Named && p.type.name.empty()) {
        const Type& fill = (*ctx.params)[i];
        if (fill.form == Type::Named && fill.name.empty()) {
          continue;
        }
        if (fill.name == "void") {
          RecordThreadStop(s, "E0102", "parameters cannot have type void",
                           p.span);
          return false;
        }
        p.type = fill;
        filled = true;
        if (current_function && f.generics.empty() &&
            NeedsSubstitution(p.type)) {
          f.generics = current_function->generics;
        }
      }
    }
  }
  for (const auto& p : f.parameters) {
    if (p.type.form == Type::Named && p.type.name.empty()) {
      RecordThreadStop(s, "E0102",
                       "closure parameter '" + p.name +
                           "' requires a type annotation (no immediate "
                           "expected callable type)",
                       p.span);
      return false;
    }
  }
  return filled;
}

}  // namespace Agni
