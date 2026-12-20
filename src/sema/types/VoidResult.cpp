#include "sema/types/VoidResult.hpp"

#include <string>
#include <utility>

#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/GenericParam.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni {

namespace {
const char* Explanation(ValueRequirement::Kind kind) {
  switch (kind) {
    case ValueRequirement::Kind::Field:
      return "struct fields cannot have type void";
    case ValueRequirement::Kind::TypeArgument:
      return "a type argument must be a value type";
    case ValueRequirement::Kind::FunctionParameter:
      return "a function pointer parameter must be a value type";
    case ValueRequirement::Kind::TupleElement:
      return "tuple elements must be value types";
    case ValueRequirement::Kind::ResultError:
      return "a result requires a non-void error type";
    case ValueRequirement::Kind::ArrayElement:
      return "array elements must be value types";
    case ValueRequirement::Kind::OptionalPayload:
      return "optional payload must be a value type";
    case ValueRequirement::Kind::ReferencePayload:
      return "reference payload must be a value type";
    case ValueRequirement::Kind::OwnerPayload:
      return "owning pointers require a value payload";
  }
  return "a value type is required";
}

}  // namespace
void VoidResultUse::Fail(const Program& p, Source& source, Span span,
                         ValueRequirement::Kind kind) {
  std::string reason = Explanation(kind);
  const auto* site = current;
  if (!site || &site->program != &p) {
    RecordThreadStop(source, "E0102", std::move(reason), span);
    return;
  }
  const std::string message = site->callback
                                  ? "this callback returns `void`. Return a "
                                    "value so the call can store "
                                    "its result"
                                  : "this call requires a value type for its "
                                    "result, but received `void`";
  Diagnostic diagnostic{"E0102", message, site->use,
                        site->caller.Locate(site->use)};
  if (site->callback && site->declaration) {
    diagnostic.m_Related.push_back(
        {site->declaration->Locate(site->callback->m_Span),
         "callable bound declared here"});
  }
  diagnostic.m_Related.push_back({source.Locate(span), std::move(reason)});
  RecordThreadStop(site->caller, std::move(diagnostic));
}

}  // namespace Agni
