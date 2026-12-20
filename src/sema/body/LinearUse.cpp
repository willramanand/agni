#include "sema/body/LinearUse.hpp"

#include <string>
#include <string_view>
#include <utility>

#include "diagnostic_rules.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Ast.hpp"
#include "model/Type.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/Linear.hpp"
#include "source/Span.hpp"

namespace Agni
{

// A wildcard / unlisted element is dropped by the match arm. In a generic fn a
// parameter type may need cleanup in some instance: record it (instances
// substitute the type and lowering skips paths whose concrete type needs none).
auto MayNeedDrop(const Type& t) -> bool
{
    return t.NeedsCleanup() || TypeMentionsParameter(t);
}
// DF.4a (spec 9 Linear): E0208 for a linear value that would end without a
// move.
void FailForeignDestructure(const Program& program, Source& s, const Type& type, std::string_view what, Span span)
{
    RecordThreadStop(s, DiagnosticRules::make_diagnostic(s, DiagnosticRules::linear_foreign, span,
                                                         std::string(what) + LinearConsumeHint(program, type),
                                                         "destructure",
                                                         "Use a consuming operation provided by the defining module."));
}
void FailUnconsumed(const Program& program, Source& s, const Type& type, std::string_view what, Span span,
                    const Expr* value, const char* operation)
{
    std::string message(what);
    message += LinearConsumeHint(program, type);
    if (value)
    {
        RecordThreadStop(s, DiagnosticRules::make_diagnostic(
                                s, DiagnosticRules::linear_unused, span, std::move(message), operation,
                                "Pass the value to a consumer or return it to the caller.", {},
                                {{"expression", value->m_Span, "this expression produces a linear value"}}));
        return;
    }
    RecordThreadStop(s,
                     DiagnosticRules::make_diagnostic(s, DiagnosticRules::linear_pattern, span, std::move(message),
                                                      operation, "Bind the linear value and consume it in the arm."));
}

} // namespace Agni
