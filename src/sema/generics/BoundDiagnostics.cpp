#include "sema/generics/BoundDiagnostics.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "DiagnosticRules.hpp"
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
#include "sema/generics/MarkerBounds.hpp"
#include "sema/generics/PlainBounds.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

namespace
{
// D555: a StringView may view borrowed bytes (`utf8::view`), so it is a
// borrowed type like `Slice<u8>` (spec section 6 `ref struct` storage rule):
// locals, parameters and returns only, never a struct / enum field, `own`
// payload or array element. The borrow engine still sees StringView as a plain
// value; the storage ban is what keeps a borrowed view from escaping.
// `stores_borrow` lives in model/borrow_traits.h (D665 instance check shares
// it). DF.3a (D122): E0213 text for a borrowed argument bound to a plain `T`
// (hint: `<ref T>`).
auto BorrowedArgumentMessage(const Program& program, const GenericParam& p, const Type& argument,
                             std::string_view owner) -> std::string
{
    std::string message = "generic type arguments cannot be borrowed references: type ";
    message += DisplayDiagnosticType(program, argument);
    message += " borrows, but '";
    message += p.m_Name;
    message += "' in '";
    message += owner;
    message += "' does not admit borrowed types (declare `<ref ";
    message += p.m_Name;
    message += ">`)";
    return message;
}
} // namespace
// The instance may have been requested in another module, or through a type
// alias. Resolve the actual parameter list by identity, never by matching the
// type name.
auto BoundOwner(const Program& program, const std::vector<GenericParam>& parameters) -> const Unit*
{
    const auto k_Owns = [&](const auto& decl)
    {
        return &decl.m_Generics == &parameters;
    };
    for (const auto& unit : program.m_Units)
    {
        const auto& module = unit->m_Module;
        if (std::ranges::any_of(module.m_Structures, k_Owns) || std::ranges::any_of(module.m_Enumerations, k_Owns) ||
            std::ranges::any_of(module.m_Aliases, k_Owns))
        {
            return unit.get();
        }
    }
    return nullptr;
}
void RejectBorrowedArgument(const Program& program, Source& source, Span span, const GenericParam& parameter,
                            const Type& argument, std::string_view name, const Unit* owner, bool call,
                            std::optional<Span> input)
{
    auto diagnostic = DiagnosticRules::Error(
        source, call ? DiagnosticRules::k_BorrowedCall : DiagnosticRules::k_BorrowedType, span,
        BorrowedArgumentMessage(program, parameter, argument, name), call ? "call" : "instantiate-type",
        "Pass owned data or review the entire borrowing design. A struct that "
        "stores borrowed "
        "fields must be a ref struct, and a returned borrow needs a source.");
    if (diagnostic.m_Facts)
    {
        auto& origins = diagnostic.m_Facts->m_Origin;
        if (owner && parameter.m_Span.m_Start < parameter.m_Span.m_End &&
            parameter.m_Span.m_End <= owner->m_Source->m_Text.size())
        {
            origins.push_back({"contract", owner->m_Source->Locate(parameter.m_Span),
                               "'" + parameter.m_Name +
                                   "' excludes borrowed types here. Check result "
                                   "storage before admitting borrows."});
        }
        if (input && input->m_Start < input->m_End && input->m_End <= source.m_Text.size())
        {
            origins.push_back(
                {"argument", source.Locate(*input), "this argument corresponds to '" + parameter.m_Name + "'"});
        }
    }
    RecordThreadStop(source, std::move(diagnostic));
}
// R4-10 (D1010): why `t` does not copy, naming the first failing part ("" when
// it copies or no part explains it). Mirrors copy eligibility (spec 9): linear,
// owners, `&mut`, a destructor, an unbounded parameter, then fields / payloads
// in order. Depth-capped (a by-value cycle is a layout error reported
// elsewhere).
auto CopyReason(const Program& program, const Type& t, int depth) -> std::string
{
    if (depth > 32 || t.Copyable())
    {
        return {};
    }
    const auto k_Shown = "`" + DisplayDiagnosticType(program, t) + "`";
    const auto k_Part = [&](const Type& inner)
    {
        const auto k_Why = CopyReason(program, inner, depth + 1);
        return k_Why.empty() ? "`" + DisplayDiagnosticType(program, inner) + "` does not copy" : k_Why;
    };
    switch (t.m_Form)
    {
    case Type::Form::Owner:
        return k_Shown + " is an owner (it moves)";
    case Type::Form::MutableReference:
        return k_Shown + " is an exclusive reference";
    case Type::Form::Parameter:
        return k_Shown + " has no `" + DisplayDiagnosticType(program, t) + ": Copy` bound";
    case Type::Form::Array:
    case Type::Form::Optional:
        return t.m_Element ? "its element " + k_Part(*t.m_Element) : std::string();
    case Type::Form::Result:
        return t.m_Element && !t.m_Element->Copyable() ? "its value " + k_Part(*t.m_Element)
               : t.m_Error                             ? "its error " + k_Part(*t.m_Error)
                                                       : std::string();
    case Type::Form::Named:
    case Type::Form::SharedReference:
    case Type::Form::Pointer:
    case Type::Form::ConstPointer:
    case Type::Form::Interface:
    case Type::Form::FnPointer:
    case Type::Form::Tuple:
        break;
    }
    if (t.m_Form != Type::Form::Named)
    {
        return {};
    }
    if (t.m_Traits && t.m_Traits->m_Linear)
    {
        return k_Shown + " is linear";
    }
    const std::vector<Field>* fields = nullptr;
    if (const auto k_S = program.m_Structures->find(t.m_Name); k_S != program.m_Structures->end())
    {
        const auto* root = k_S->second->m_InstanceOf ? k_S->second->m_InstanceOf : k_S->second;
        if (root->m_NotCopy)
        {
            const std::string k_At = LocateDeclSpan(program, root->m_ModuleName, root->m_NotCopySpan);
            return k_Shown + " opted out of Copy" + (k_At.empty() ? std::string() : " at " + k_At);
        }
        if (program.m_StrictCapabilityPromises && root->m_PublicSymbol && !root->m_Tuple && !root->m_PromisedCopy &&
            !root->m_PromisedPlain)
        {
            return k_Shown + " is a public type without `impl Copy`";
        }
        if (k_S->second->HasDestructor())
        {
            return k_Shown + " has a destructor";
        }
        fields = &k_S->second->m_Fields;
    }
    if (fields)
    {
        for (const auto& field : *fields)
        {
            if (!field.m_Type.Copyable())
            {
                return "field `" + field.m_Name + ": " + DisplayDiagnosticType(program, field.m_Type) +
                       "`: " + k_Part(field.m_Type);
            }
        }
    }
    if (const auto k_E = program.m_Enumerations->find(t.m_Name); k_E != program.m_Enumerations->end())
    {
        const auto* root = k_E->second->m_InstanceOf ? k_E->second->m_InstanceOf : k_E->second;
        if (root->m_NotCopy)
        {
            const std::string k_At = LocateDeclSpan(program, root->m_ModuleName, root->m_NotCopySpan);
            return k_Shown + " opted out of Copy" + (k_At.empty() ? std::string() : " at " + k_At);
        }
        if (program.m_StrictCapabilityPromises && root->m_PublicSymbol && !root->m_PromisedCopy &&
            !root->m_PromisedPlain)
        {
            return k_Shown + " is a public type without `impl Copy`";
        }
        if (k_E->second->HasDestructor())
        {
            return k_Shown + " has a destructor";
        }
        for (const auto& variant : k_E->second->m_Variants)
        {
            for (const auto& field : variant.m_Fields)
            {
                if (!field.m_Type.Copyable())
                {
                    return "variant `" + variant.m_Name + "` payload `" + DisplayDiagnosticType(program, field.m_Type) +
                           "`: " + k_Part(field.m_Type);
                }
            }
        }
    }
    return {};
}
// The unmet-bound message tail for the builtin structural bounds (Copy, Plain,
// Share, Transfer).
auto BoundFailureTail(const Program& program, const std::string& boundName, const Type& argument) -> std::string
{
    if (boundName == "Copy")
    {
        const auto k_Why = CopyReason(program, argument);
        return k_Why.empty() ? std::string() : ": " + k_Why;
    }
    if (boundName == "Plain")
    {
        return PlainFailureTail(program, argument);
    }
    if (boundName == "Share" || boundName == "Transfer")
    {
        return MarkerFailureTail(program, argument, boundName == "Share");
    }
    if (boundName == "ReloadSafe")
    {
        return MarkerFailureTail(program, argument, MarkerKind::ReloadSafe);
    }
    return {};
}
// SA.6: a `/// help: <text>` line in a function's doc block is its own
// unmet-bound hint
// ("; <text>"), so std says what to call instead without a checker name check
// (`fn Cell<T: Copy>.get`: "use `replace` or `into_inner`"). Empty when it has
// none. The checker sees no attached docs (doc tooling attaches them), so the
// `///` block is read from the source lines directly above the declaration.
auto DeclaredBoundHelp(const Program& program, const Function& f) -> std::string
{
    constexpr std::string_view k_Tag = "/// help: ";
    for (const auto& unit : program.m_Units)
    {
        const std::string_view k_Text = unit->m_Source->m_Text;
        for (const auto& declared : unit->m_Module.m_Functions)
        {
            if (declared.m_Name != f.m_Name || declared.m_Span.m_Start != f.m_Span.m_Start ||
                f.m_Span.m_Start > k_Text.size())
            {
                continue;
            }
            size_t end = k_Text.rfind('\n', f.m_Span.m_Start == 0 ? 0 : f.m_Span.m_Start - 1);
            while (end != std::string_view::npos && end > 0)
            {
                const size_t k_Begin = k_Text.rfind('\n', end - 1);
                const size_t k_From = k_Begin == std::string_view::npos ? 0 : k_Begin + 1;
                auto line = k_Text.substr(k_From, end - k_From);
                line.remove_prefix(std::min(line.find_first_not_of(" \t"), line.size()));
                if (line.ends_with('\r'))
                {
                    line.remove_suffix(1);
                }
                if (!line.starts_with("///"))
                {
                    break;
                }
                if (line.starts_with(k_Tag))
                {
                    std::string hint = "; ";
                    hint += line.substr(k_Tag.size());
                    return hint;
                }
                end = k_Begin;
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
auto MissingBoundHint(const Program& program, const Type& argument, const Interface* interface) -> std::string
{
    if (!interface || interface->m_Requirements.empty() || argument.m_Form != Type::Form::Named || argument.m_Args)
    {
        return {};
    }
    const char* keyword = nullptr;
    if (const auto k_Found = program.m_Structures->find(argument.m_Name);
        k_Found != program.m_Structures->end() && !k_Found->second->m_InstanceOf)
    {
        keyword = "struct ";
    }
    else if (program.m_Enumerations->contains(argument.m_Name))
    {
        keyword = "enum ";
    }
    if (!keyword)
    {
        return {};
    }
    std::string type = argument.m_Name;
    type = type.substr(type.rfind('.') + 1);
    std::string path = interface->m_ModuleName;
    path = path.substr(path.rfind('.') + 1);
    path += "::";
    path += interface->m_Name;
    std::string method = interface->m_Requirements[0].m_Name;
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

} // namespace Agni
