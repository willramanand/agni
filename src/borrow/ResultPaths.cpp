#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "borrow/Engine.hpp"
#include "borrow/FlowState.hpp"
#include "borrow/Places.hpp"
#include "borrow/Work.hpp"
#include "diagnostic_rules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "sema/Linear.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Identifier.hpp"

namespace Agni::BorrowInternal
{

void BorrowChecker::ResultPaths(const Type& type, Projection prefix, Facts<Projection>& paths, bool oneLevel) const
{
    // Unbounded by count: every result path is a distinct Result inside one
    // value, so the paths are bounded by the value's storage (storage_limit), and
    // the recursion depth by the type nesting and aggregate nesting guards.
    if (!m_GenericResults.Tracks(type))
    {
        return;
    }
    // An opaque parameter has one position for both kinds of duty.
    if (type.m_Form == Type::Form::Parameter)
    {
        paths.Insert(prefix);
        return;
    }
    // DF.4a (spec 9 Linear): a linear root is itself one obligation (E0208),
    // beside the positions its fields hold; only a move of the whole value ends
    // it.
    if (type.m_Form == Type::Form::Named && type.m_Traits->m_LinearRoot)
    {
        paths.Insert(prefix);
    }
    if (type.m_Form == Type::Form::Result)
    {
        paths.Insert(prefix);
        auto success = prefix;
        success.insert(success.end(), {0, 0});
        Descend(*type.m_Element, std::move(success), paths, oneLevel);
        prefix.insert(prefix.end(), {1, 0});
        Descend(*type.m_Error, std::move(prefix), paths, oneLevel);
    }
    else if (type.m_Form == Type::Form::Optional)
    {
        prefix.push_back(k_OptionalPayload);
        Descend(*type.m_Element, std::move(prefix), paths, oneLevel);
    }
    else if (type.m_Form == Type::Form::Owner)
    {
        // The obligation follows the owner path (R4a.7): positions behind the
        // handle stay one summary until a place projects into them, so a recursive
        // type (`next: own Node?`) lists finitely many.
        prefix.push_back(k_OwnerDeref);
        Summarize(*type.m_Element, std::move(prefix), paths);
    }
    else if (type.m_Form == Type::Form::Named)
    {
        if (type.m_Traits->m_Enumeration)
        {
            const auto& variants = m_Program.m_Enumerations->at(type.m_Name)->m_Variants;
            for (size_t v = 0; v < variants.size(); ++v)
            {
                for (size_t f = 0; f < variants[v].m_Fields.size(); ++f)
                {
                    auto field = prefix;
                    field.push_back(v);
                    field.push_back(f);
                    Descend(variants[v].m_Fields[f].m_Type, std::move(field), paths, oneLevel);
                }
            }
        }
        else
        {
            const auto& fields = m_Program.m_Structures->at(type.m_Name)->m_Fields;
            for (size_t f = 0; f < fields.size(); ++f)
            {
                auto field = prefix;
                field.push_back(f);
                Descend(fields[f].m_Type, std::move(field), paths, oneLevel);
            }
        }
    }
    else
    {
        FailBorrow(m_Source, "E9000", "internal error: indirect result storage reached value analysis",
                   m_Function.m_Span);
        return;
    }
}

void BorrowChecker::Summarize(const Type& type, Projection prefix, Facts<Projection>& paths) const
{
    if (!m_GenericResults.Tracks(type))
    {
        return;
    }
    auto [found, inserted] = m_SummaryIndex.emplace(&type, m_SummaryTypes.size());
    if (inserted)
    {
        m_SummaryTypes.push_back(&type);
    }
    prefix.push_back(k_EveryResult);
    prefix.push_back(found->second);
    paths.Insert(prefix);
}

auto BorrowChecker::TypeAt(const Type& type, const Projection& path, size_t from) const -> const Type*
{
    const Type* current = &type;
    for (size_t i = from; i < path.size();)
    {
        if (current->m_Form == Type::Form::Array && current->m_Length != Type::k_Unsized &&
            current->m_Element->ContainsBorrow())
        {
            current = current->m_Element.get(); // PF1.b (D1036): no position of its own
        }
        else if ((current->m_Form == Type::Form::Optional && path[i] == k_OptionalPayload) ||
                 (current->m_Form == Type::Form::Owner && path[i] == k_OwnerDeref))
        {
            current = current->m_Element.get();
            ++i;
        }
        else if (current->m_Form == Type::Form::Result && i + 1 < path.size() && path[i] <= 1 && path[i + 1] == 0)
        {
            current = path[i] == 0 ? current->m_Element.get() : current->m_Error.get();
            i += 2;
        }
        else if (current->m_Form == Type::Form::Named && current->m_Traits && current->m_Traits->m_Enumeration)
        {
            const auto& variants = m_Program.m_Enumerations->at(current->m_Name)->m_Variants;
            if (i + 1 >= path.size() || path[i] >= variants.size() || path[i + 1] >= variants[path[i]].m_Fields.size())
            {
                return nullptr;
            }
            current = &variants[path[i]].m_Fields[path[i + 1]].m_Type;
            i += 2;
        }
        else if (current->m_Form == Type::Form::Named)
        {
            const auto k_Found = m_Program.m_Structures->find(current->m_Name);
            if (k_Found == m_Program.m_Structures->end() || path[i] >= k_Found->second->m_Fields.size())
            {
                return nullptr;
            }
            current = &k_Found->second->m_Fields[path[i]].m_Type;
            ++i;
        }
        else
        {
            return nullptr;
        }
    }
    return current;
}

auto BorrowChecker::HasElementProjection(const Type& owner, const Type& element) const -> bool
{
    std::vector<const Type*> work{&owner};
    std::unordered_set<const Type*> seen;
    while (!work.empty())
    {
        const auto* type = work.back();
        work.pop_back();
        Charge(1);
        if (*type == element)
        {
            return true;
        }
        if (!type->ContainsLinear() || (type->m_Traits && type->m_Traits->m_NeverDrops) || !seen.insert(type).second)
        {
            continue;
        }
        Facts<Projection> fields;
        ResultPaths(*type, {}, fields, true);
        if (BorrowAborted())
        {
            return false;
        }
        Charge(fields.Size());
        for (const auto& field : fields)
        {
            if (Summary(field))
            {
                work.push_back(m_SummaryTypes[field.back()]);
            }
        }
    }
    return false;
}

void BorrowChecker::BindingOrigin(DiagnosticFacts& facts, int id, const char* subject) const
{
    if (id < 0)
    {
        return;
    }
    const auto k_Bind = [&](std::string_view name, Span at)
    {
        if (ValidIdentifier(name) && at.m_Start < at.m_End && at.m_End <= m_Source.m_Text.size())
        {
            facts.m_Place = name;
            facts.m_Origin.push_back({"declaration", m_Source.Locate(at), subject + facts.m_Place + "' declared here"});
        }
    };
    for (const auto& p : m_Function.m_Parameters)
    {
        if (p.m_Symbol == id)
        {
            k_Bind(p.m_Name, p.m_Span);
            return;
        }
    }
    for (const auto& step : m_Cfg.m_Instructions)
    {
        if (const auto* st = step.m_Stmt;
            st && st->m_Symbol == id && (st->m_Kind == Stmt::Kind::Binding || st->m_Kind == Stmt::Kind::IfLet))
        {
            k_Bind(st->m_Name, st->m_Span);
            return;
        }
        if (const auto* arm = step.m_Arm)
        {
            for (size_t i = 0; i < arm->m_Symbols.size() && i < arm->m_Bindings.size(); ++i)
            {
                if (arm->m_Symbols[i] == id)
                {
                    k_Bind(arm->m_Bindings[i], arm->m_Span);
                    return;
                }
            }
        }
    }
}

void BorrowChecker::CheckRollback(const Type& type, const Facts<Projection>& pending, Span span,
                                  CancellationPoint point, int id) const
{
    if (!type.ContainsLinear() || pending.Empty())
    {
        return;
    }
    std::vector<const Type*> work;
    std::unordered_set<const Type*> seen;
    const auto k_Enqueue = [&](const Type& sub)
    {
        if (sub.ContainsLinear() && seen.insert(&sub).second)
        {
            work.push_back(&sub);
        }
    };
    const auto k_CheckRoot = [&](const Type& at)
    {
        if (at.m_Form != Type::Form::Named || !at.m_Traits || !at.m_Traits->m_LinearRoot)
        {
            return;
        }
        if (!at.m_Traits->m_Destructor)
        {
            auto diagnostic =
                diagnostic_rules::error(m_Source, diagnostic_rules::linear_rollback, span,
                                        "cancellation " + std::string(point.m_Description) +
                                            " could drop a live linear `" + DisplayDiagnosticType(m_Program, at) +
                                            "` without rollback. Supply a synchronous `drop fn` or consume "
                                            "the value before suspension",
                                        point.m_Operation,
                                        point.m_Suspension ? "Consume the value before suspension or provide "
                                                             "synchronous rollback."
                                                           : "Cancellation can precede the first instruction. "
                                                             "Provide synchronous "
                                                             "rollback or acquire the value inside the body.");
            auto& facts = *diagnostic.m_Facts;
            BindingOrigin(facts, id, "linear obligation on '");
            if (point.m_Suspension)
            {
                facts.m_Origin.push_back(
                    {"suspension", m_Source.Locate(span), "cancellation is possible at this suspension"});
            }
            FailBorrow(m_Source, std::move(diagnostic));
            return;
        }
        // A generic owner can drop its storage while silently abandoning
        // elements held behind a pointer. D869 makes each admitted linear
        // argument part of the owner's duty even without a visible field.
        const auto k_Hidden = [&](const auto& instance)
        {
            if (!instance.m_InstanceOf)
            {
                return;
            }
            const auto& params = instance.m_InstanceOf->m_Generics;
            Charge(instance.m_InstanceArgs.size());
            for (size_t i = 0; i < instance.m_InstanceArgs.size() && i < params.size(); ++i)
            {
                const auto& arg = instance.m_InstanceArgs[i];
                if (params[i].m_Linear && arg.ContainsLinear() && !HasElementProjection(at, arg))
                {
                    k_Enqueue(arg);
                }
            }
        };
        if (at.m_Traits->m_Enumeration)
        {
            const auto* item = m_Program.m_Enumerations->at(at.m_Name);
            if (!item->m_RefEnum)
            {
                k_Hidden(*item);
            }
        }
        else
        {
            const auto* item = m_Program.m_Structures->at(at.m_Name);
            if (!item->m_RefStruct)
            {
                k_Hidden(*item);
            }
        }
    };
    const auto k_Visit = [&](const Type& base, const Facts<Projection>& paths)
    {
        Charge(1 + paths.Size());
        for (const auto& path : paths)
        {
            if (BorrowAborted())
            {
                return;
            }
            if (Summary(path))
            {
                k_Enqueue(*m_SummaryTypes[path.back()]);
            }
            else if (const auto* at = TypeAt(base, path, 0))
            {
                k_CheckRoot(*at);
            }
        }
    };
    k_Visit(type, pending);
    while (!work.empty() && !BorrowAborted())
    {
        const auto* sub = work.back();
        work.pop_back();
        Facts<Projection> paths;
        ResultPaths(*sub, {}, paths, true);
        if (BorrowAborted())
        {
            return;
        }
        k_Visit(*sub, paths);
    }
}

void BorrowChecker::FailLinear(const Local& local, std::string_view what, Span span, int id, std::string operation)
{
    std::string message(what);
    message += LinearConsumeHint(m_Program, local.m_Type);
    // Joins union pending paths, so the presence of a path alone is not proof.
    // A ready whole linear root carries its own obligation on every incoming
    // path. A field overwrite concerns the field, not its enclosing root.
    // Parameters start with a summary of the entire value. The receiver
    // of a consuming method is exempt from its own root obligation.
    const bool k_Receiver = m_Function.m_LinearConsumer && !m_Function.m_Parameters.empty() &&
                            m_Function.m_Parameters.front().m_Symbol == id;
    const bool k_Definite =
        !k_Receiver && operation != "overwrite-field" && local.m_Status == Local::Status::Ready &&
        local.m_MovedFields.empty() && local.m_Type.m_Form == Type::Form::Named && local.m_Type.m_Traits &&
        local.m_Type.m_Traits->m_LinearRoot &&
        std::ranges::any_of(local.m_PendingResults,
                            [&](const Projection& path)
                            {
                                return path.empty() || (path.size() == 2 && Summary(path) &&
                                                        *m_SummaryTypes[path.back()] == local.m_Type);
                            });
    auto diagnostic = diagnostic_rules::error(
        m_Source, k_Definite ? diagnostic_rules::linear_pending : diagnostic_rules::linear_possible, span,
        std::move(message), std::move(operation),
        "Ensure every incoming path transfers the "
        "outstanding value to a consumer.");
    if (diagnostic.m_Facts.has_value())
    {
        BindingOrigin(*diagnostic.m_Facts, id, "linear obligation on '");
    }
    FailBorrow(m_Source, std::move(diagnostic));
}

auto BorrowChecker::ProjectResults(const Facts<Projection>& paths, const Projection& prefix) const -> Facts<Projection>
{
    Facts<Projection> result;
    for (const auto& path : paths)
    {
        const size_t k_Base = path.size() - 2;
        if (Summary(path) && prefix.size() > k_Base &&
            std::equal(path.begin(), path.begin() + static_cast<std::ptrdiff_t>(k_Base), prefix.begin()))
        {
            if (const auto* type = TypeAt(*m_SummaryTypes[path.back()], prefix, k_Base))
            {
                Summarize(*type, {}, result);
            }
        }
        else if (Within(path, prefix))
        {
            result.Insert(Projection(path.begin() + static_cast<std::ptrdiff_t>(prefix.size()), path.end()));
        }
    }
    return result;
}

void BorrowChecker::ExpandToward(Facts<Projection>& paths, const Projection& prefix, bool inclusive) const
{
    for (;;)
    {
        std::optional<Projection> found;
        for (const auto& path : paths)
        {
            const size_t k_Base = path.size() - 2;
            if (Summary(path) && (k_Base < prefix.size() || (inclusive && k_Base == prefix.size())) &&
                std::equal(path.begin(), path.begin() + static_cast<std::ptrdiff_t>(k_Base), prefix.begin()))
            {
                found = path;
                break;
            }
        }
        if (!found)
        {
            return;
        }
        paths.EraseIf(
            [&](const Projection& path)
            {
                return path == *found;
            });
        const auto& type = *m_SummaryTypes[found->back()];
        found->resize(found->size() - 2);
        ResultPaths(type, std::move(*found), paths, true);
        if (BorrowAborted())
        {
            return;
        }
    }
}

auto BorrowChecker::ReleasedBySelfDrop(int id, const Local& local) const -> bool
{
    if (!m_Function.m_LinearConsumer || id != m_Function.m_Parameters.front().m_Symbol ||
        local.m_Type.m_Form != Type::Form::Named || !local.m_Type.m_Traits || !local.m_Type.m_Traits->m_Destructor ||
        local.m_Type.m_Traits->m_Enumeration)
    {
        return false;
    }
    const auto& fields = m_Program.m_Structures->at(local.m_Type.m_Name)->m_Fields;
    return std::ranges::all_of(local.m_PendingResults,
                               [&](const Projection& path)
                               {
                                   if (const auto* at =
                                           Summary(path) ? m_SummaryTypes[path.back()] : TypeAt(local.m_Type, path, 0);
                                       at && !at->ContainsLinear())
                                   {
                                       return true;
                                   }
                                   if (path.empty() || path.front() >= fields.size())
                                   {
                                       return false;
                                   }
                                   const auto& field = fields[path.front()].m_Type;
                                   return field.m_Form == Type::Form::Optional && !field.NullNiche() &&
                                          field.ContainsLinear() && !field.ContainsResult();
                               });
}

void BorrowChecker::CheckResults(const State& state, Span span, bool errorExit)
{
    CheckHoles(state, span);
    if (BorrowAborted())
    {
        return;
    }
    if (state.HeldResults().m_Definite)
    {
        FailBorrow(m_Source, "E0301", "this exit would discard an earlier unhandled result argument", span);
        return;
    }
    for (const int k_Slot : state.HeldResults().m_Slots)
    {
        m_GenericResults.Abandon(static_cast<size_t>(k_Slot));
    }
    // The pending index, not every local (one unit each). Pick a stable binding
    // for E0208.
    Charge(1 + state.Pending().Size());
    const Local* linear = nullptr;
    int linearId = -1;
    for (const int k_Id : state.Pending())
    {
        const auto* local = state.Local(k_Id);
        if (local && !local->m_PendingResults.Empty())
        {
            if (AnyResult(local->m_Type, local->m_PendingResults))
            {
                FailBorrow(m_Source, "E0301",
                           "a result must be handled or explicitly discarded on every "
                           "exit path",
                           span);
                return;
            }
            if (AbandonPaths(local->m_Type, local->m_PendingResults) && !errorExit && (!linear || k_Id < linearId) &&
                !ReleasedBySelfDrop(k_Id, *local))
            {
                linear = local; // the lowest id: deterministic across engines
                linearId = k_Id;
            }
        }
    }
    if (linear)
    {
        FailLinear(*linear, "a linear value is not consumed before this exit", span, linearId, "exit");
        return;
    }
    if (CloseCheck() || LivenessWorkReport())
    {
        // Test hooks: the index covers every local with obligations; the locals
        // still in the state feed `end_locals` (forward-work line).
        size_t locals = 0;
        state.ForEachLocal(
            [&](int id, const Local& local)
            {
                ++locals;
                if (!local.m_PendingResults.Empty() && !state.Pending().Contains(id))
                {
                    FailBorrow(m_Source, "E9000",
                               "internal error: a local with pending results is missing from the "
                               "index",
                               span);
                }
            });
        m_EndLocals = std::max(m_EndLocals, locals);
    }
}

} // namespace Agni::BorrowInternal
