#include "sema/body/ClosureBorrows.hpp"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "DiagnosticRules.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/BorrowTraits.hpp"
#include "model/Function.hpp"
#include "model/Type.hpp"
#include "sema/body/BorrowedResults.hpp"
#include "source/Span.hpp"

namespace Agni
{

namespace
{
// Mirrors ResultBorrows.cpp so closures apply the same exclusive-source rule
// as ordinary functions: a shared outer reference to a mutable-borrow-carrying
// container does not grant exclusive access for a direct mutable result.
auto HasDirectMutableReference(const Type& t) -> bool
{
    switch (t.m_Form)
    {
    case Type::Form::MutableReference:
        return true;
    case Type::Form::SharedReference:
    case Type::Form::Pointer:
    case Type::Form::ConstPointer:
    case Type::Form::FnPointer:
        return false;
    case Type::Form::Named:
    case Type::Form::Parameter:
    case Type::Form::Interface:
        return t.ContainsMutableBorrow();
    case Type::Form::Tuple:
        return t.m_Params && std::ranges::any_of(*t.m_Params, HasDirectMutableReference);
    case Type::Form::Optional:
    case Type::Form::Owner:
    case Type::Form::Array:
        return t.m_Element && HasDirectMutableReference(*t.m_Element);
    case Type::Form::Result:
        return (t.m_Element && HasDirectMutableReference(*t.m_Element)) ||
               (t.m_Error && HasDirectMutableReference(*t.m_Error));
    }
    return false;
}
} // namespace

void ValidateClosureBorrowResult(Source& s, Function& f, const Type& out)
{
    if (ReferencesBorrowing(out))
    {
        RecordThreadStop(s, DiagnosticRules::MakeDiagnostic(
                                s, DiagnosticRules::k_ClosureReference, f.m_Span,
                                "returning a reference to a ref struct is not supported yet", "return-from-closure",
                                "The checker cannot track a closure result's nested loans. "
                                "Return an owned value or a reference to an individual borrowed "
                                "field instead.",
                                {},
                                {{"contract", DiagnosticRules::Signature(f),
                                  "this closure would return a reference carrying other "
                                  "loans"}}));
        return;
    }
    // Only a user parameter (or `self` -> inserted `$env` under `from self`) can
    // supply a closure's returned loan.
    const auto k_MatchName = [&](const std::string& name, size_t i)
    {
        return name == "self" ? f.m_Parameters[i].m_Name == "$env"
                              : (f.m_Parameters[i].m_Name != "$env" && f.m_Parameters[i].m_Name == name);
    };
    if (!f.m_BorrowSource)
    {
        if (!f.m_BorrowFrom.empty())
        {
            for (size_t i = 0; i < f.m_Parameters.size(); ++i)
            {
                if (k_MatchName(f.m_BorrowFrom, i))
                {
                    f.m_BorrowSource = i;
                    break;
                }
            }
            if (!f.m_BorrowSource || !f.m_Parameters[*f.m_BorrowSource].m_Type.ContainsBorrow())
            {
                RecordThreadStop(
                    s, DiagnosticRules::MakeDiagnostic(
                           s, DiagnosticRules::k_BorrowInvalidInput, f.m_Span, "'from' must name a borrowed input",
                           "declare-source",
                           "Name a borrowed parameter that can supply the returned "
                           "reference.",
                           f.m_BorrowFrom,
                           {{"declaration", f.m_BorrowSource ? f.m_Parameters[*f.m_BorrowSource].m_Span : Span{},
                             "this parameter does not carry a borrow"}}));
                return;
            }
            if (!f.m_BorrowFromMore.empty())
            {
                auto more = std::make_shared<std::vector<size_t>>();
                for (const auto& name : f.m_BorrowFromMore)
                {
                    std::optional<size_t> index;
                    for (size_t i = 0; i < f.m_Parameters.size(); ++i)
                    {
                        if (k_MatchName(name, i))
                        {
                            index = i;
                            break;
                        }
                    }
                    if (!index || !f.m_Parameters[*index].m_Type.ContainsBorrow())
                    {
                        RecordThreadStop(s, DiagnosticRules::MakeDiagnostic(
                                                s, DiagnosticRules::k_BorrowInvalidInput, f.m_Span,
                                                "'from' must name a borrowed input", "declare-source",
                                                "Name a borrowed parameter that can supply the returned "
                                                "reference.",
                                                name,
                                                {{"declaration", index ? f.m_Parameters[*index].m_Span : Span{},
                                                  "this parameter does not carry a borrow"}}));
                        return;
                    }
                    if (*index == *f.m_BorrowSource || std::find(more->begin(), more->end(), *index) != more->end())
                    {
                        RecordThreadStop(
                            s, DiagnosticRules::MakeDiagnostic(
                                   s, DiagnosticRules::k_BorrowDuplicateInput, f.m_Span,
                                   "'from' names an input more than once", "declare-source",
                                   "List each borrowed input only once.", name,
                                   {{"declaration", f.m_Parameters[*index].m_Span, "this input was already listed"}}));
                        return;
                    }
                    more->push_back(*index);
                }
                f.m_BorrowSourcesMore = std::move(more);
            }
        }
        else
        {
            std::vector<size_t> more;
            for (size_t i = 0; i < f.m_Parameters.size(); ++i)
            {
                const auto& p = f.m_Parameters[i];
                if (p.m_Name != "$env" && p.m_Type.ContainsBorrow())
                {
                    if (!f.m_BorrowSource)
                    {
                        f.m_BorrowSource = i;
                    }
                    else
                    {
                        more.push_back(i);
                    }
                }
            }
            if (!more.empty())
            {
                f.m_BorrowSourcesMore = std::make_shared<const std::vector<size_t>>(std::move(more));
            }
        }
    }
    if (!f.m_BorrowSource && !StaticTextResult(out))
    {
        RecordThreadStop(
            s, DiagnosticRules::MakeDiagnostic(s, DiagnosticRules::k_BorrowMissingInput, f.m_Span,
                                               "a returned borrow requires a borrowed input", "declare-result",
                                               "Return an owned value or borrow from an input that lives long "
                                               "enough."));
        return;
    }
    const bool k_DirectMut = HasDirectMutableReference(out);
    const auto k_Exclusive = [&](size_t index) -> bool
    {
        const Type& t = f.m_Parameters[index].m_Type;
        return t.ContainsMutableBorrow() && (!k_DirectMut || t.m_Form != Type::Form::SharedReference);
    };
    bool exclusiveSource = f.m_BorrowSource && k_Exclusive(*f.m_BorrowSource);
    if (f.m_BorrowSourcesMore)
    {
        for (const size_t k_I : *f.m_BorrowSourcesMore)
        {
            exclusiveSource = exclusiveSource || k_Exclusive(k_I);
        }
    }
    const bool k_NeedsExclusive =
        k_DirectMut || (out.ContainsMutableBorrow() && !(out.m_Form == Type::Form::SharedReference && out.m_Element &&
                                                         out.m_Element->m_Form == Type::Form::Parameter));
    if (k_NeedsExclusive && !exclusiveSource)
    {
        std::string place;
        Span contractSpan = f.m_Span;
        const char* contractMsg = "the closure returns a mutable borrow here";
        if (f.m_BorrowSource && *f.m_BorrowSource < f.m_Parameters.size())
        {
            const auto& bp = f.m_Parameters[*f.m_BorrowSource];
            place = bp.m_Name;
            contractSpan = bp.m_Span;
            contractMsg = "the result borrows from this input";
        }
        RecordThreadStop(s, DiagnosticRules::MakeDiagnostic(
                                s, DiagnosticRules::k_BorrowExclusiveInput, f.m_Span,
                                "a mutable returned borrow requires an exclusive input", "declare-result",
                                "Return a shared view for read-only access or borrow "
                                "from an exclusive input.",
                                std::move(place), {{"contract", contractSpan, contractMsg}}));
        return;
    }
}

} // namespace Agni
