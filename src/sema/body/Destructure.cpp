#include "sema/body/Destructure.hpp"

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
#include "sema/body/LinearUse.hpp"
#include "sema/body/LocalTypes.hpp"
#include "sema/body/References.hpp"
#include "sema/types/Facts.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

// R4-4 (spec 6 destructuring): the pattern of a destructuring `let` against its
// value. Field privacy is checked by the `move $dN.f` bindings that follow.
void CheckDestructure(Program& program, Unit& unit, Source& s, const BindingScopes& scopes, const Stmt& st)
{
    const auto& pattern = *st.m_Destructure;
    const bool k_ByRef = pattern.m_AllowRef && st.m_Type.Reference();
    const Type& target = k_ByRef ? *st.m_Type.m_Element : st.m_Type;
    if (pattern.m_Tuple)
    {
        const Structure* tup = TupleStructure(program, target);
        if (!tup)
        {
            RecordThreadStop(s, "E0102",
                             "tuple destructuring requires a tuple value, found " +
                                 DisplayDiagnosticType(program, st.m_Type),
                             st.m_Expr->m_Span);
            return;
        }
        const bool k_ArityOk =
            pattern.m_Rest ? (tup->m_Fields.size() >= pattern.m_Arity) : (tup->m_Fields.size() == pattern.m_Arity);
        if (!k_ArityOk)
        {
            RecordThreadStop(s, "E0102",
                             "tuple destructuring pattern has " + std::to_string(pattern.m_Arity) +
                                 (pattern.m_Rest ? "+ elements" : " elements") + ", but the tuple has " +
                                 std::to_string(tup->m_Fields.size()),
                             st.m_Span);
            return;
        }
        std::vector<bool> listed(tup->m_Fields.size(), false);
        for (const size_t k_Idx : pattern.m_Indices)
        {
            listed[k_Idx] = true;
        }
        for (size_t i = 0; i < tup->m_Fields.size() && !k_ByRef; ++i)
        {
            if (listed[i])
            {
                continue;
            }
            const auto& field = tup->m_Fields[i];
            const char* how = i < pattern.m_Arity ? "`_`" : "`..`";
            if (field.m_Type.ContainsLinear())
            {
                RecordThreadStop(s, DiagnosticRules::make_diagnostic(
                                        s, DiagnosticRules::linear_pattern, st.m_Span,
                                        std::string(how) + " cannot drop linear tuple element ." + std::to_string(i) +
                                            "; bind it and consume it",
                                        "destructure", "Bind and consume the linear element.", {},
                                        {{"expression", st.m_Expr->m_Span, "this tuple carries a linear value"}}));
                return;
            }
            if (field.m_Type.ContainsResult())
            {
                RecordThreadStop(s, "E0301",
                                 std::string(how) + " cannot drop tuple element ." + std::to_string(i) +
                                     " holding a result; bind it and handle it",
                                 st.m_Span);
                return;
            }
        }
        return;
    }
    const auto k_Found = target.m_Form == Type::Form::Named && target.m_Traits && !target.m_Traits->m_Enumeration
                             ? program.m_Structures->find(target.m_Name)
                             : program.m_Structures->end();
    if (k_Found == program.m_Structures->end() || k_Found->second->m_Tuple)
    {
        std::string message = "a destructuring `let` needs a struct value, found ";
        message += DisplayDiagnosticType(program, st.m_Type);
        RecordThreadStop(s, "E0102", message, st.m_Expr->m_Span);
        return;
    }
    const Structure& structure = *k_Found->second;
    if (!pattern.m_Type.m_Name.Empty() && pattern.m_Type.m_Name != "void")
    {
        std::string_view written = pattern.m_Type.m_Name.Str();
        if (const auto k_Cut = written.find_last_of(":."); k_Cut != std::string_view::npos)
        {
            written.remove_prefix(k_Cut + 1);
        }
        bool same = written == structure.m_Name;
        if (same && pattern.m_Type.m_Args)
        {
            const Type k_Resolved = ResolveLocalType(program, unit, scopes, pattern.m_Type, st.m_Span);
            if (HasThreadBail())
            {
                return;
            }
            same = k_Resolved.m_Name == target.m_Name;
        }
        if (!same)
        {
            std::string message = "this pattern destructures '";
            message += pattern.m_Type.m_Name.Str();
            message += "', but the value is ";
            message += DisplayDiagnosticType(program, st.m_Type);
            RecordThreadStop(s, "E0102", message, st.m_Span);
            return;
        }
    }
    const bool k_Foreign = structure.m_ModuleName != unit.m_Module.m_Name;
    // Argument-linear instances (`Tag<Txn>` of a `<linear T>` parameter, D869)
    // count as linear too: `..` in a foreign module would otherwise end them
    // silently.
    if (!k_ByRef && k_Foreign && (structure.m_Linear || target.m_Traits->m_LinearRoot))
    {
        FailForeignDestructure(program, s, target, "a linear struct can be destructured only in its defining module",
                               st.m_Span);
        return;
    }
    if (!k_ByRef && k_Foreign && structure.HasDestructor())
    {
        std::string message = "destructuring '";
        message += structure.m_Name;
        message += "' would skip its destructor; only its defining module may (move the "
                   "whole value instead)";
        RecordThreadStop(s, "E0206", message, st.m_Span);
        return;
    }
    std::vector<bool> listed(structure.m_Fields.size(), false);
    for (size_t i = 0; i < pattern.m_Fields.size(); ++i)
    {
        const auto k_Field = std::ranges::find_if(structure.m_Fields,
                                                  [&](const Field& f)
                                                  {
                                                      return f.m_Name == pattern.m_Fields[i];
                                                  });
        if (k_Field == structure.m_Fields.end())
        {
            std::string message = "struct '";
            message += structure.m_Name;
            message += "' has no field '";
            message += pattern.m_Fields[i];
            message += '\'';
            RecordThreadStop(s, "E0102", message, pattern.m_Spans[i]);
            return;
        }
        const auto k_Index = static_cast<size_t>(k_Field - structure.m_Fields.begin());
        if (listed[k_Index])
        {
            std::string message = "field '";
            message += pattern.m_Fields[i];
            message += "' is listed twice";
            RecordThreadStop(s, "E0102", message, pattern.m_Spans[i]);
            return;
        }
        listed[k_Index] = true;
        if (pattern.m_Names[i] != pattern.m_Fields[i])
        {
            if (const auto* owner = FindUnitByModule(program, structure.m_ModuleName))
            {
                IndexLink(program, s, pattern.m_Spans[i], Describe(*owner, structure, structure.m_Fields[k_Index]));
            }
        }
        if (!k_ByRef && pattern.m_Names[i] == "_")
        {
            if (structure.m_Fields[k_Index].m_Type.ContainsLinear())
            {
                RecordThreadStop(s, DiagnosticRules::make_diagnostic(
                                        s, DiagnosticRules::linear_pattern, pattern.m_Spans[i],
                                        "`_` cannot drop linear field '" + structure.m_Fields[k_Index].m_Name +
                                            "'; bind it and consume it",
                                        "destructure", "Bind and consume the linear field.",
                                        structure.m_Fields[k_Index].m_Name,
                                        {{"expression", st.m_Expr->m_Span, "this value contains the linear field"}}));
                return;
            }
            if (structure.m_Fields[k_Index].m_Type.ContainsResult())
            {
                RecordThreadStop(s, "E0301",
                                 "`_` cannot drop field '" + structure.m_Fields[k_Index].m_Name +
                                     "' holding a result; bind it and handle it",
                                 pattern.m_Spans[i]);
                return;
            }
        }
    }
    for (size_t i = 0; i < structure.m_Fields.size(); ++i)
    {
        if (listed[i])
        {
            continue;
        }
        const auto& field = structure.m_Fields[i];
        if (!pattern.m_Rest)
        {
            std::string message = "the pattern does not list field '";
            message += field.m_Name;
            message += "' of '";
            message += structure.m_Name;
            message += "'; bind it or end the pattern with `..`";
            RecordThreadStop(s, "E0102", message, st.m_Span);
            return;
        }
        if (!k_ByRef && field.m_Type.ContainsLinear())
        {
            std::string message = "`..` cannot drop the linear field '";
            message += field.m_Name;
            message += "'; bind it and consume it";
            RecordThreadStop(s, DiagnosticRules::make_diagnostic(
                                    s, DiagnosticRules::linear_pattern, st.m_Span, std::move(message), "destructure",
                                    "Bind and consume the linear field.", field.m_Name,
                                    {{"expression", st.m_Expr->m_Span, "this value contains the linear field"}}));
            return;
        }
        if (!k_ByRef && field.m_Type.ContainsResult())
        {
            std::string message = "`..` cannot drop the field '";
            message += field.m_Name;
            message += "' holding a result; bind it and handle it";
            RecordThreadStop(s, "E0301", message, st.m_Span);
            return;
        }
    }
}

} // namespace Agni
