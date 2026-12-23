#include "sema/generics/MarkerBounds.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "DiagnosticRules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "language/Capabilities.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/generics/ParameterLookup.hpp"
#include "sema/generics/PlainBounds.hpp"
#include "sema/types/Facts.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Identifier.hpp"

namespace Agni
{

namespace
{

// Each marker query is a conjunction. Visit each resolved nominal instance once
// per marker, keeping the coinductive assumption on a back edge. The first
// failure ends the entire walk, so no provisional answer escapes a cycle or a
// parameter scope.
struct MarkerWalk
{
    std::unordered_map<const void*, uint8_t> m_Visited;
    // The explanatory walk follows the same failing branch as the structural
    // check. Record only the declarations on that branch, in their own units.
    std::vector<DiagnosticOrigin>* m_Origins = nullptr;
    void Origin(const Program& program, const std::string& module, Span span, std::string role,
                std::string message) const
    {
        if (!m_Origins || span.m_Start >= span.m_End)
        {
            return;
        }
        for (const auto& unit : program.m_Units)
        {
            if (unit->m_Module.m_Name == module && span.m_End <= unit->m_Source->m_Text.size())
            {
                m_Origins->push_back({std::move(role), unit->m_Source->Locate(span), std::move(message)});
                return;
            }
        }
    }
    auto First(const void* instance, MarkerKind kind) -> bool
    {
        auto& seen = m_Visited[instance];
        const auto k_Bit = static_cast<uint8_t>(1u << static_cast<unsigned>(kind));
        if ((seen & k_Bit) != 0)
        {
            return false;
        }
        seen |= k_Bit;
        return true;
    }
};
// H4.1 (spec 12 rules 6-7) + RO.7 (`ReloadSafe`): explain why `t` fails
// `Share`, `Transfer`, or `ReloadSafe`. Settled subtrees short-circuit in O(1)
// via TypeCapabilities().
auto MarkerRule(const Program& program, const Type& t, MarkerKind kind, MarkerWalk& walk, std::string* why) -> bool
{
    const auto k_CapsHas = [&](const Type& ty, MarkerKind k)
    {
        const Caps k_C = TypeCapabilities(program, ty);
        return k == MarkerKind::Share ? k_C.m_Share : k == MarkerKind::Transfer ? k_C.m_Transfer : k_C.m_ReloadSafe;
    };
    if (k_CapsHas(t, kind))
    {
        return true;
    }
    const auto k_Fail = [&](auto&& reason)
    {
        if (why)
        {
            *why = reason();
        }
        return false;
    };
    const auto k_Shown = [&]
    {
        return "`" + DisplayDiagnosticType(program, t) + "`";
    };
    const char* marker = kind == MarkerKind::Share ? "Share" : kind == MarkerKind::Transfer ? "Transfer" : "ReloadSafe";
    switch (t.m_Form)
    {
    case Type::Form::Parameter:
        if (const auto* p = ScopeTypeParameter(program, t);
            p && (kind == MarkerKind::Share      ? p->m_ShareBound
                  : kind == MarkerKind::Transfer ? p->m_TransferBound
                                                 : p->m_ReloadSafeBound))
        {
            return true;
        }
        return k_Fail(
            [&]
            {
                return k_Shown() + " has no `" + DisplayDiagnosticType(program, t) + ": " + marker + "` bound";
            });
    case Type::Form::Pointer:
    case Type::Form::ConstPointer:
        return k_Fail(
            [&]
            {
                return k_Shown() + " is a raw pointer";
            });
    case Type::Form::Interface:
        return k_Fail(
            [&]
            {
                return k_Shown() + " is an interface (dynamic type unknown)";
            });
    case Type::Form::FnPointer:
        if (kind == MarkerKind::ReloadSafe)
        {
            return k_Fail(
                [&]
                {
                    return k_Shown() + " is a function pointer";
                });
        }
        return true;
    case Type::Form::SharedReference:
    case Type::Form::MutableReference:
    {
        if (kind == MarkerKind::ReloadSafe)
        {
            return k_Fail(
                [&]
                {
                    return k_Shown() + " is a borrowed reference";
                });
        }
        if (t.m_Element->m_Form == Type::Form::Interface)
        {
            if (t.InterfaceRefMeetsMarker(kind == MarkerKind::Share, kind == MarkerKind::Transfer))
            {
                return true;
            }
            if (t.m_Form == Type::Form::SharedReference)
            {
                return k_Fail(
                    [&]
                    {
                        return k_Shown() + " is an interface reference that does not retain a `Share` guarantee";
                    });
            }
            return k_Fail(
                [&]
                {
                    return k_Shown() + " is an interface reference";
                });
        }
        // `&T`: both need T Share; `&mut T`: the same marker of T.
        const MarkerKind k_InnerKind = t.m_Form == Type::Form::SharedReference ? MarkerKind::Share : kind;
        std::string inner;
        if (MarkerRule(program, *t.m_Element, k_InnerKind, walk, why ? &inner : nullptr))
        {
            return true;
        }
        return k_Fail(
            [&]
            {
                return "its referent " + inner;
            });
    }
    case Type::Form::Owner:
        if (kind == MarkerKind::Transfer && t.m_Element->FnInterfaceTransfer())
        {
            return true;
        }
        if (t.m_Element->m_Form == Type::Form::Interface)
        {
            return k_Fail(
                [&]
                {
                    return k_Shown() + " owns an interface value";
                });
        }
        [[fallthrough]];
    case Type::Form::Array:
    case Type::Form::Optional:
    {
        std::string inner;
        if (MarkerRule(program, *t.m_Element, kind, walk, why ? &inner : nullptr))
        {
            return true;
        }
        return k_Fail(
            [&]
            {
                return "its element " + inner;
            });
    }
    case Type::Form::Result:
    {
        std::string inner;
        if (!MarkerRule(program, *t.m_Element, kind, walk, why ? &inner : nullptr))
        {
            return k_Fail(
                [&]
                {
                    return "its value " + inner;
                });
        }
        if (!MarkerRule(program, *t.m_Error, kind, walk, why ? &inner : nullptr))
        {
            return k_Fail(
                [&]
                {
                    return "its error " + inner;
                });
        }
        return true;
    }
    case Type::Form::Tuple:
        if (t.m_Params)
        {
            for (const auto& elem : *t.m_Params)
            {
                std::string inner;
                if (!MarkerRule(program, elem, kind, walk, why ? &inner : nullptr))
                {
                    return k_Fail(
                        [&]
                        {
                            return "its element " + inner;
                        });
                }
            }
            return true;
        }
        return false;
    case Type::Form::Named:
        break;
    }
    if (t.m_Traits && t.m_Traits->m_InteriorRoot && kind == MarkerKind::Share)
    {
        return k_Fail(
            [&]
            {
                return k_Shown() + " is InteriorMut (mutable behind `&`)";
            });
    }
    const std::string& name = t.m_Name.Str();
    if (kind == MarkerKind::ReloadSafe &&
        ((t.m_Traits && t.m_Traits->m_Borrows) || t.RefStruct() || name.find("$closure") != std::string::npos))
    {
        return k_Fail(
            [&]
            {
                return k_Shown() + " carries borrows or closure state";
            });
    }
    const auto k_FieldsHold =
        [&](const std::vector<Field>& fields, const std::string& owner, const std::string& module, bool capture)
    {
        for (const auto& field : fields)
        {
            std::string inner;
            if (!MarkerRule(program, field.m_Type, kind, walk, why ? &inner : nullptr))
            {
                return k_Fail(
                    [&]
                    {
                        if (walk.m_Origins && ValidIdentifier(field.m_Name))
                        {
                            walk.Origin(program, module, field.m_Span, capture ? "capture" : "field",
                                        std::string(capture ? "capture '" : "field '") + field.m_Name + "' of type " +
                                            DisplayDiagnosticType(program, field.m_Type) + " does not satisfy " +
                                            marker);
                        }
                        std::string text = "`";
                        text += owner;
                        text += '.';
                        text += field.m_Name;
                        text += ": ";
                        text += DisplayDiagnosticType(program, field.m_Type);
                        text += "` -> ";
                        text += inner;
                        return text;
                    });
            }
        }
        return true;
    };
    const auto k_OverrideHolds =
        [&](const std::vector<GenericParam>& generics, const std::vector<uint8_t>& needs, const std::vector<Type>& args)
    {
        static constexpr std::pair<MarkerKind, uint8_t> k_Table[] = {
            {MarkerKind::Share, k_MarkerNeedShare},
            {MarkerKind::Transfer, k_MarkerNeedTransfer},
            {MarkerKind::ReloadSafe, k_MarkerNeedReloadSafe},
        };
        for (size_t i = 0; i < needs.size() && i < args.size(); ++i)
        {
            for (const auto& [k_ReqKind, k_Bit] : k_Table)
            {
                if (!(needs[i] & k_Bit))
                {
                    continue;
                }
                std::string inner;
                if (!MarkerRule(program, args[i], k_ReqKind, walk, why ? &inner : nullptr))
                {
                    return k_Fail(
                        [&]
                        {
                            const char* reqName = k_ReqKind == MarkerKind::Share      ? "Share"
                                                  : k_ReqKind == MarkerKind::Transfer ? "Transfer"
                                                                                      : "ReloadSafe";
                            std::string text = k_Shown();
                            text += " opts in only when its parameter '";
                            text += i < generics.size() ? generics[i].m_Name : std::string("?");
                            text += "' is ";
                            text += reqName;
                            text += "; its argument ";
                            text += inner;
                            return text;
                        });
                }
            }
        }
        return true;
    };
    if (program.m_Structures)
    {
        if (const auto k_Found = program.m_Structures->find(name); k_Found != program.m_Structures->end())
        {
            if (!walk.First(k_Found->second, kind))
            {
                return true;
            }
            const auto& s = *k_Found->second;
            const auto* root = s.m_InstanceOf ? s.m_InstanceOf : &s;
            if (const auto* fn = root->m_AsyncFn; fn && kind != MarkerKind::ReloadSafe)
            {
                // Async callers see a stable contract, even after the transform
                // replaces the placeholder fields with a frame. A generic instance
                // starts with substituted parameter fields. In a laid-out frame the
                // same parameters occupy the first slots, before all locals and
                // children. Never consult the instance's transient Function pointer
                // after partitioning.
                const auto k_Policy = TaskPolicy(*fn);
                if (k_Policy == "local" || (kind == MarkerKind::Share && k_Policy == "no_share"))
                {
                    return k_Fail(
                        [&]
                        {
                            walk.Origin(program, root->m_ModuleName, fn->m_Span, "contract",
                                        "this operation is @task::" + std::string(k_Policy));
                            return "operation '" + fn->m_Name + "' is @task::" + std::string(k_Policy);
                        });
                }
                for (size_t i = 0; i < fn->m_Parameters.size(); ++i)
                {
                    const auto& p = fn->m_Parameters[i];
                    const auto* type = &p.m_Type;
                    if (s.m_InstanceOf)
                    {
                        if (!s.m_AsyncSlots.empty() && i >= s.m_AsyncSlots.size())
                        {
                            return false;
                        }
                        const size_t k_Index = s.m_AsyncSlots.empty() ? i : s.m_AsyncSlots[i].m_Value;
                        if (k_Index >= s.m_Fields.size())
                        {
                            return false;
                        }
                        type = &s.m_Fields[k_Index].m_Type;
                    }
                    std::string inner;
                    if (!MarkerRule(program, *type, kind, walk, why ? &inner : nullptr))
                    {
                        return k_Fail(
                            [&]
                            {
                                walk.Origin(program, root->m_ModuleName, p.m_Span, "declaration",
                                            "the operation holds parameter '" + p.m_Name + "'");
                                return "operation '" + fn->m_Name + "' holds parameter '" + p.m_Name + "': " + inner;
                            });
                    }
                }
                return true;
            }
            const bool k_Negated = kind == MarkerKind::Share      ? root->m_NotShare
                                   : kind == MarkerKind::Transfer ? root->m_NotTransfer
                                                                  : root->m_NotReloadSafe;
            if (k_Negated)
            {
                const Span k_OptSpan = kind == MarkerKind::Share      ? root->m_NotShareSpan
                                       : kind == MarkerKind::Transfer ? root->m_NotTransferSpan
                                                                      : root->m_NotReloadSafeSpan;
                return k_Fail(
                    [&]
                    {
                        walk.Origin(program, root->m_ModuleName, k_OptSpan, "opt-out",
                                    "opted out of " + std::string(marker) + " here");
                        const std::string k_At = LocateDeclSpan(program, root->m_ModuleName, k_OptSpan);
                        return k_Shown() + " opted out of " + marker + (k_At.empty() ? std::string() : " at " + k_At);
                    });
            }
            const bool k_Opted = kind == MarkerKind::Share      ? root->m_UnsafeShare
                                 : kind == MarkerKind::Transfer ? root->m_UnsafeTransfer
                                                                : root->m_UnsafeReloadSafe;
            if (k_Opted)
            {
                const auto& needs = kind == MarkerKind::Share      ? root->m_ShareNeeds
                                    : kind == MarkerKind::Transfer ? root->m_TransferNeeds
                                                                   : root->m_ReloadSafeNeeds;
                return k_OverrideHolds(root->m_Generics, needs, s.m_InstanceArgs);
            }
            return k_FieldsHold(s.m_Fields, why ? DisplayDiagnosticType(program, t) : std::string(), root->m_ModuleName,
                                root->m_Closure != nullptr);
        }
    }
    if (program.m_Enumerations)
    {
        if (const auto k_Found = program.m_Enumerations->find(name); k_Found != program.m_Enumerations->end())
        {
            if (!walk.First(k_Found->second, kind))
            {
                return true;
            }
            const auto& e = *k_Found->second;
            const auto* root = e.m_InstanceOf ? e.m_InstanceOf : &e;
            const bool k_Negated = kind == MarkerKind::Share      ? root->m_NotShare
                                   : kind == MarkerKind::Transfer ? root->m_NotTransfer
                                                                  : root->m_NotReloadSafe;
            if (k_Negated)
            {
                const Span k_OptSpan = kind == MarkerKind::Share      ? root->m_NotShareSpan
                                       : kind == MarkerKind::Transfer ? root->m_NotTransferSpan
                                                                      : root->m_NotReloadSafeSpan;
                return k_Fail(
                    [&]
                    {
                        walk.Origin(program, root->m_ModuleName, k_OptSpan, "opt-out",
                                    "opted out of " + std::string(marker) + " here");
                        const std::string k_At = LocateDeclSpan(program, root->m_ModuleName, k_OptSpan);
                        return k_Shown() + " opted out of " + marker + (k_At.empty() ? std::string() : " at " + k_At);
                    });
            }
            const bool k_Opted = kind == MarkerKind::Share      ? root->m_UnsafeShare
                                 : kind == MarkerKind::Transfer ? root->m_UnsafeTransfer
                                                                : root->m_UnsafeReloadSafe;
            if (k_Opted)
            {
                const auto& needs = kind == MarkerKind::Share      ? root->m_ShareNeeds
                                    : kind == MarkerKind::Transfer ? root->m_TransferNeeds
                                                                   : root->m_ReloadSafeNeeds;
                return k_OverrideHolds(root->m_Generics, needs, e.m_InstanceArgs);
            }
            for (const auto& variant : e.m_Variants)
            {
                if (!k_FieldsHold(variant.m_Fields, DisplayDiagnosticType(program, t) + "." + variant.m_Name,
                                  root->m_ModuleName, false))
                {
                    return false;
                }
            }
            return true;
        }
    }
    // Scalars, bool, char, void and the other builtin leaves.
    return true;
}
} // namespace
auto MarkerType(const Program& program, const Type& t, MarkerKind kind) -> bool
{
    const Caps k_C = TypeCapabilities(program, t);
    return kind == MarkerKind::Share ? k_C.m_Share : kind == MarkerKind::Transfer ? k_C.m_Transfer : k_C.m_ReloadSafe;
}
auto MarkerType(const Program& program, const Type& t, bool share) -> bool
{
    return MarkerType(program, t, share ? MarkerKind::Share : MarkerKind::Transfer);
}
// The E0863/E0864 tail: ": <path to the failing part>" or nothing.
auto MarkerFailureTail(const Program& program, const Type& t, MarkerKind kind) -> std::string
{
    if (MarkerType(program, t, kind))
    {
        return {};
    }
    MarkerWalk walk;
    std::string why;
    MarkerRule(program, t, kind, walk, &why);
    return why.empty() ? std::string() : ": " + why;
}
auto MarkerFailureTail(const Program& program, const Type& t, bool share) -> std::string
{
    return MarkerFailureTail(program, t, share ? MarkerKind::Share : MarkerKind::Transfer);
}
void RejectMarkerBound(const Program& program, Source& source, Span span, const Type& argument,
                       const GenericParam& parameter, const Unit* owner, const std::string& bound,
                       const std::string& operation, const std::string& message, const std::string& hint)
{
    const bool k_Share = bound == "Share";
    const bool k_ReloadSafe = bound == "ReloadSafe";
    const MarkerKind k_Kind = k_Share        ? MarkerKind::Share
                              : k_ReloadSafe ? MarkerKind::ReloadSafe
                                             : MarkerKind::Transfer;
    auto diagnostic =
        DiagnosticRules::Error(source,
                               k_Share        ? DiagnosticRules::k_ShareBound
                               : k_ReloadSafe ? DiagnosticRules::k_ReloadSafeBound
                                              : DiagnosticRules::k_TransferBound,
                               span, message, operation,
                               k_Share        ? "Use data that can be shared or keep access local to one thread."
                               : k_ReloadSafe ? "Keep reload-unsafe state outside reload-persistent values."
                                              : "Pass transferable data or keep the owner on its original thread.");
    MarkerWalk walk;
    if (diagnostic.m_Facts)
    {
        walk.m_Origins = &diagnostic.m_Facts->m_Origin;
    }
    std::string why;
    MarkerRule(program, argument, k_Kind, walk, &why);
    if (!why.empty())
    {
        diagnostic.m_Message += ": " + why;
    }
    diagnostic.m_Message += hint;
    // FR-307: if a closure env failed because disjoint field capture extracted a field
    // separately from a struct that may carry an `unsafe Share`/`Transfer`/`ReloadSafe`
    // impl, explain how to capture the whole value instead.
    std::vector<std::string> captureNotes;
    if (program.m_Structures)
    {
        MarkerKind fieldKind = k_Kind;
        const Type* cur = &argument;
        while (cur && (cur->Reference() || cur->m_Form == Type::Form::Owner) && cur->m_Element)
        {
            if (cur->m_Form == Type::Form::SharedReference && fieldKind == MarkerKind::Transfer)
            {
                fieldKind = MarkerKind::Share;
            }
            cur = cur->m_Element.get();
        }
        const std::string_view k_FieldBound = fieldKind == MarkerKind::Share        ? "Share"
                                              : fieldKind == MarkerKind::ReloadSafe ? "ReloadSafe"
                                                                                    : "Transfer";
        if (cur && cur->m_Form == Type::Form::Named)
        {
            if (const auto k_StructIt = program.m_Structures->find(cur->m_Name.Str());
                k_StructIt != program.m_Structures->end() && k_StructIt->second)
            {
                const Structure& env = *k_StructIt->second;
                const Structure* envRoot = env.m_InstanceOf ? env.m_InstanceOf : &env;
                if (envRoot->m_Closure)
                {
                    for (const auto& field : env.m_Fields)
                    {
                        if (MarkerType(program, field.m_Type, fieldKind))
                        {
                            continue;
                        }
                        for (const auto& cap : envRoot->m_Closure->m_ClosureCaptures)
                        {
                            if (cap.m_Name != field.m_Name || cap.m_Path.empty())
                            {
                                continue;
                            }
                            const std::string_view k_CapRoot = cap.RootName();
                            if (cap.m_Path.size() <= k_CapRoot.size() + 1)
                            {
                                continue;
                            }
                            const std::string_view k_CapSuffix(cap.m_Path.data() + k_CapRoot.size() + 1,
                                                               cap.m_Path.size() - k_CapRoot.size() - 1);
                            const std::string_view k_Borrow =
                                (!cap.m_Moved && field.m_Type.m_Form == Type::Form::MutableReference) ? "&mut " : "&";
                            std::string note = "closure captured field '";
                            note += cap.m_Path;
                            note += "' separately instead of '";
                            note += k_CapRoot;
                            note += "', so a ";
                            note += k_FieldBound;
                            note += " impl on '";
                            note += k_CapRoot;
                            note += "' does not apply; bind `let whole = ";
                            note += k_Borrow;
                            note += k_CapRoot;
                            note += ";` before the closure and read `whole.";
                            note += k_CapSuffix;
                            note += "` inside, or capture with `fn [move ";
                            note += k_CapRoot;
                            note += "](..)`";
                            captureNotes.push_back(std::move(note));
                        }
                    }
                }
            }
        }
    }
    if (!captureNotes.empty())
    {
        for (const auto& note : captureNotes)
        {
            diagnostic.m_Message += "; ";
            diagnostic.m_Message += note;
        }
        if (diagnostic.m_Facts)
        {
            for (auto& note : captureNotes)
            {
                diagnostic.m_Facts->m_Notes.push_back(std::move(note));
            }
        }
    }
    if (diagnostic.m_Facts)
    {
        auto& origins = diagnostic.m_Facts->m_Origin;
        if (owner && parameter.m_Span.m_Start < parameter.m_Span.m_End &&
            parameter.m_Span.m_End <= owner->m_Source->m_Text.size())
        {
            origins.push_back({"contract", owner->m_Source->Locate(parameter.m_Span),
                               "'" + parameter.m_Name + "' requires " + bound + " here"});
        }
        // The recursive walk unwinds from the failing leaf. Present the contract and
        // the outer capture or field before its nested cause.
        std::ranges::reverse(origins);
    }
    RecordThreadStop(source, std::move(diagnostic));
}

} // namespace Agni
