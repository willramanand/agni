#ifndef AGNI_SRC_SEMA_LOOKUP_DIAGNOSTICS_H_
#define AGNI_SRC_SEMA_LOOKUP_DIAGNOSTICS_H_

#include <string>
#include <string_view>

#include "model/type.h"
#include "source/span.h"

namespace crux {

struct Source;
struct Program;
struct Unit;
struct Expr;
struct Diagnostic;
namespace diagnostic_rules {
struct Rule;
}

Diagnostic MissingName(const Source& source, diagnostic_rules::Rule rule,
                       const std::string& name, Span span, std::string message,
                       std::string operation);
Span GenericNameSpan(const Source& source, const std::string& path,
                     const TypeArguments& args, Span fallback);
std::string GenericPath(const Expr& expression);
Span GenericNameSpan(const Source& source, const Expr& expression);
bool StringImportName(std::string_view name);

enum class MissingLookup { kType, kNullaryGenericCall, kFunction };
[[noreturn]] void FailLookup(Program& program, Unit& unit,
                             const std::string& name, Span span,
                             MissingLookup lookup,
                             const std::string& written = {});

}  // namespace crux

#endif  // AGNI_SRC_SEMA_LOOKUP_DIAGNOSTICS_H_
