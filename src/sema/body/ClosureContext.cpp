#include "sema/body/ClosureContext.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>

#include "diagnostics/Recovery.hpp"
#include "model/Function.hpp"
#include "model/Type.hpp"
#include "sema/generics/Parameters.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni {

bool ClosureNeedsInference(const Function& f) {
  if (!f.m_Closure) {
    return false;
  }
  if (f.m_InferClosureResult ||
      (f.m_Result.m_Form == Type::Form::Named && f.m_Result.m_Name.Empty())) {
    return true;
  }
  return std::ranges::any_of(f.m_Parameters, [](const Parameter& p) {
    return p.m_Type.m_Form == Type::Form::Named && p.m_Type.m_Name.Empty();
  });
}
ClosureContext ClosureContextOf(const Type* expected,
                                const Type* callback_result) {
  ClosureContext ctx;
  if (expected) {
    const Type* sig = nullptr;
    if (expected->FnPointer() || expected->FnInterface()) {
      sig = expected;
    } else if ((expected->Reference() || expected->m_Form == Type::Form::Owner) &&
               expected->m_Element && expected->m_Element->FnInterface()) {
      sig = expected->m_Element.get();
    }
    if (sig && sig->m_Params) {
      ctx.params = *sig->m_Params;
      if (sig->m_Element &&
          !(sig->m_Element->m_Form == Type::Form::Named && sig->m_Element->m_Name.Empty())) {
        ctx.result = *sig->m_Element;
      }
    }
  }
  if (callback_result) {
    if (callback_result->SignatureLeaf() && callback_result->m_Params) {
      if (!ctx.params) {
        ctx.params = *callback_result->m_Params;
      }
      if (!ctx.result && callback_result->m_Element &&
          !(callback_result->m_Element->m_Form == Type::Form::Named &&
            callback_result->m_Element->m_Name.Empty())) {
        ctx.result = *callback_result->m_Element;
      }
    } else if (!ctx.result && !(callback_result->m_Form == Type::Form::Named &&
                                callback_result->m_Name.Empty())) {
      ctx.result = *callback_result;
    }
  }
  return ctx;
}
bool FillClosureContext(Source& s, const Function* current_function,
                        Function& f, const ClosureContext& ctx,
                        Span literal_span) {
  const size_t user_count = f.m_Parameters.size();
  bool filled = false;
  const bool any_omitted =
      std::ranges::any_of(f.m_Parameters, [](const Parameter& p) {
        return p.m_Type.m_Form == Type::Form::Named && p.m_Type.m_Name.Empty();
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
      auto& p = f.m_Parameters[i];
      if (p.m_Type.m_Form == Type::Form::Named && p.m_Type.m_Name.Empty()) {
        const Type& fill = (*ctx.params)[i];
        if (fill.m_Form == Type::Form::Named && fill.m_Name.Empty()) {
          continue;
        }
        if (fill.m_Name == "void") {
          RecordThreadStop(s, "E0102", "parameters cannot have type void",
                           p.m_Span);
          return false;
        }
        p.m_Type = fill;
        filled = true;
        if (current_function && f.m_Generics.empty() &&
            NeedsSubstitution(p.m_Type)) {
          f.m_Generics = current_function->m_Generics;
        }
      }
    }
  }
  for (const auto& p : f.m_Parameters) {
    if (p.m_Type.m_Form == Type::Form::Named && p.m_Type.m_Name.Empty()) {
      RecordThreadStop(s, "E0102",
                       "closure parameter '" + p.m_Name +
                           "' requires a type annotation (no immediate "
                           "expected callable type)",
                       p.m_Span);
      return false;
    }
  }
  return filled;
}

}  // namespace Agni
