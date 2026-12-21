#include "lsp/NavigationOwnership.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "analysis/Resolution.hpp"
#include "analysis/ResolutionIndex.hpp"
#include "doc/Model.hpp"
#include "lsp/Documents.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Type.hpp"
#include "sema/ReceiverView.hpp"
#include "source/Span.hpp"
#include "syntax/PathSpans.hpp"

namespace Agni::Lsp
{
namespace
{

auto UnitByPath(const Program& program, const std::string& path) -> const Unit*
{
    for (const auto& u : program.m_Units)
    {
        if (u->m_Source && u->m_Source->m_Path == path)
        {
            return u.get();
        }
    }
    return nullptr;
}

struct LocalBindingInfo
{
    const Function* m_Fn = nullptr;
    const Type* m_Type = nullptr;
    int m_Symbol = -1;
    const Expr* m_Initializer = nullptr;
    std::string m_Name;
};

auto FindLocalBinding(const Module& module, const std::string& text, Span decl) -> std::optional<LocalBindingInfo>
{
    if (decl.m_End <= decl.m_Start || decl.m_End > text.size())
    {
        return std::nullopt;
    }
    const std::string k_Name = text.substr(decl.m_Start, decl.m_End - decl.m_Start);
    const Function* enclosing = nullptr;
    for (const auto& f : module.m_Functions)
    {
        if (f.m_Span.m_Start <= decl.m_Start && decl.m_End <= f.m_Span.m_End)
        {
            if (!enclosing ||
                (f.m_Span.m_End - f.m_Span.m_Start) < (enclosing->m_Span.m_End - enclosing->m_Span.m_Start))
            {
                enclosing = &f;
            }
        }
    }
    if (!enclosing)
    {
        return std::nullopt;
    }
    const auto k_SameSpan = [](Span a, Span b)
    {
        return a.m_Start == b.m_Start && a.m_End == b.m_End;
    };
    for (const auto& p : enclosing->m_Parameters)
    {
        if (p.m_Name == k_Name && k_SameSpan(IdentifierSpan(text, p.m_Span, p.m_Name), decl))
        {
            return LocalBindingInfo{enclosing, &p.m_Type, p.m_Symbol, nullptr, p.m_Name};
        }
    }
    struct Finder
    {
        const Function* m_Enclosing = nullptr;
        const std::string& m_Text;
        const std::string& m_Name;
        Span m_Decl;
        std::optional<LocalBindingInfo> m_Found;
        void VisitExpr(const Expr& e)
        {
            if (m_Found)
            {
                return;
            }
            for (const auto& a : e.m_Args)
            {
                if (a)
                {
                    VisitExpr(*a);
                }
            }
            for (const auto& arm : e.m_Arms)
            {
                if (!arm || m_Found)
                {
                    continue;
                }
                if (arm->m_Span.m_Start <= m_Decl.m_Start && m_Decl.m_End <= arm->m_Span.m_End)
                {
                    if (arm->m_Guard)
                    {
                        VisitExpr(*arm->m_Guard);
                    }
                    if (arm->m_Expr)
                    {
                        VisitExpr(*arm->m_Expr);
                    }
                    if (arm->m_Body)
                    {
                        VisitStmt(*arm->m_Body);
                    }
                    if (m_Found)
                    {
                        return;
                    }
                    const size_t k_N = std::min({arm->m_Bindings.size(), arm->m_Symbols.size(), arm->m_Types.size()});
                    for (size_t i = 0; i < k_N; ++i)
                    {
                        if (arm->m_Symbols[i] >= 0 && arm->m_Bindings[i] == m_Name &&
                            IdentifierSpan(m_Text, arm->m_Span, arm->m_Bindings[i]).m_Start == m_Decl.m_Start &&
                            IdentifierSpan(m_Text, arm->m_Span, arm->m_Bindings[i]).m_End == m_Decl.m_End)
                        {
                            m_Found = LocalBindingInfo{m_Enclosing, &arm->m_Types[i], arm->m_Symbols[i], nullptr,
                                                       arm->m_Bindings[i]};
                            return;
                        }
                    }
                }
            }
        }
        void VisitStmt(const Stmt& st)
        {
            if (m_Found)
            {
                return;
            }
            if ((st.m_Kind == Stmt::Kind::Binding || st.m_Kind == Stmt::Kind::IfLet || st.m_Kind == Stmt::Kind::For) &&
                st.m_Symbol >= 0 && st.m_Name == m_Name && st.m_Span.m_Start <= m_Decl.m_Start &&
                m_Decl.m_End <= st.m_Span.m_End)
            {
                const Span k_Id = IdentifierSpan(m_Text, st.m_Span, st.m_Name);
                if (k_Id.m_Start == m_Decl.m_Start && k_Id.m_End == m_Decl.m_End)
                {
                    m_Found = LocalBindingInfo{m_Enclosing, &st.m_Type, st.m_Symbol,
                                               st.m_Kind == Stmt::Kind::Binding ? st.m_Expr.Get() : nullptr, st.m_Name};
                    return;
                }
            }
            for (const Expr* e : {st.m_Expr.Get(), st.m_Condition.Get(), st.m_Place.Get()})
            {
                if (e)
                {
                    VisitExpr(*e);
                }
            }
            for (const auto& sInner : st.m_Statements)
            {
                if (sInner)
                {
                    VisitStmt(*sInner);
                }
            }
            for (const auto* branch : {st.m_Body.Get(), st.m_Otherwise.Get(), st.m_Init.Get(), st.m_Increment.Get()})
            {
                if (branch)
                {
                    VisitStmt(*branch);
                }
            }
        }
    };
    Finder finder{enclosing, text, k_Name, decl, std::nullopt};
    if (enclosing->m_Body)
    {
        finder.VisitStmt(*enclosing->m_Body);
    }
    return finder.m_Found;
}

auto ClosureFromExpr(const Program& program, const Module& module, const Expr* e, int depth = 0) -> const Function*
{
    if (!e || depth > 16)
    {
        return nullptr;
    }
    if (e->m_Type.m_Form == Type::Form::Named && program.m_Structures)
    {
        if (const auto k_It = program.m_Structures->find(e->m_Type.m_Name);
            k_It != program.m_Structures->end() && k_It->second->m_Closure)
        {
            return k_It->second->m_Closure;
        }
    }
    if (e->m_Kind == Expr::Kind::Name && e->m_Text.starts_with("$closure"))
    {
        for (const auto& f : module.m_Functions)
        {
            if (f.m_Name == e->m_Text && f.m_Closure)
            {
                return &f;
            }
        }
    }
    for (const auto& a : e->m_Args)
    {
        if (const auto* hit = ClosureFromExpr(program, module, a.Get(), depth + 1))
        {
            return hit;
        }
    }
    return nullptr;
}

enum class CapQuery
{
    Copy,
    Transfer,
    Share
};

auto CapFailingPath(const Program& program, const Type& t, CapQuery query, std::set<std::string>& seen, int depth = 0)
    -> std::string
{
    if (depth > 24)
    {
        return {};
    }
    const Caps k_C = t.Caps();
    if ((query == CapQuery::Copy && k_C.m_Copyable) || (query == CapQuery::Transfer && k_C.m_Transfer) ||
        (query == CapQuery::Share && k_C.m_Share))
    {
        return {};
    }
    const std::string k_Shown = "`" + DisplayType(t) + "`";
    switch (t.m_Form)
    {
    case Type::Form::Owner:
        if (query == CapQuery::Copy)
        {
            return k_Shown + " is an owner (`own`)";
        }
        return t.m_Element ? CapFailingPath(program, *t.m_Element, query, seen, depth + 1) : k_Shown;
    case Type::Form::MutableReference:
        if (query == CapQuery::Copy)
        {
            return k_Shown + " is an exclusive reference";
        }
        return t.m_Element ? CapFailingPath(program, *t.m_Element, query, seen, depth + 1) : k_Shown;
    case Type::Form::SharedReference:
        return t.m_Element ? CapFailingPath(program, *t.m_Element, CapQuery::Share, seen, depth + 1) : k_Shown;
    case Type::Form::Pointer:
    case Type::Form::ConstPointer:
        return k_Shown + " is a raw pointer";
    case Type::Form::Interface:
        return k_Shown + " is a dynamically dispatched interface";
    case Type::Form::Parameter:
        return k_Shown + " lacks `" +
               std::string(query == CapQuery::Copy       ? "Copy"
                           : query == CapQuery::Transfer ? "Transfer"
                                                         : "Share") +
               "` bound";
    case Type::Form::Array:
    case Type::Form::Optional:
        return t.m_Element ? CapFailingPath(program, *t.m_Element, query, seen, depth + 1) : k_Shown;
    case Type::Form::Result:
    {
        if (t.m_Element)
        {
            if (auto w = CapFailingPath(program, *t.m_Element, query, seen, depth + 1); !w.empty())
            {
                return w;
            }
        }
        return t.m_Error ? CapFailingPath(program, *t.m_Error, query, seen, depth + 1) : std::string();
    }
    case Type::Form::Named:
    {
        if (!seen.insert(t.m_Name.Str()).second)
        {
            return {};
        }
        if (query == CapQuery::Copy && t.m_Traits && t.m_Traits->m_Linear)
        {
            return k_Shown + " is linear";
        }
        if (program.m_Structures)
        {
            if (const auto k_It = program.m_Structures->find(t.m_Name); k_It != program.m_Structures->end())
            {
                const Structure& st = *k_It->second;
                const Structure* root = st.m_InstanceOf ? st.m_InstanceOf : &st;
                if (query == CapQuery::Copy)
                {
                    if (root->m_NotCopy)
                    {
                        return k_Shown + " opted out of `Copy` (`!Copy`)";
                    }
                    if (program.m_StrictCapabilityPromises && root->m_PublicSymbol && !root->m_Tuple &&
                        !root->m_PromisedCopy && !root->m_PromisedPlain)
                    {
                        return k_Shown + " is a public type without `impl Copy`";
                    }
                    if (st.HasDestructor())
                    {
                        return k_Shown + " defines `drop fn`";
                    }
                }
                else if ((query == CapQuery::Transfer && root->m_NotTransfer) ||
                         (query == CapQuery::Share && root->m_NotShare))
                {
                    return k_Shown + " opted out of `" +
                           std::string(query == CapQuery::Transfer ? "Transfer" : "Share") + "`";
                }
                for (const auto& f : st.m_Fields)
                {
                    if (const auto k_W = CapFailingPath(program, f.m_Type, query, seen, depth + 1); !k_W.empty())
                    {
                        return "field `" + f.m_Name + ": " + DisplayType(f.m_Type) + "` (" + k_W + ")";
                    }
                }
            }
        }
        if (program.m_Enumerations)
        {
            if (const auto k_It = program.m_Enumerations->find(t.m_Name); k_It != program.m_Enumerations->end())
            {
                const Enumeration& en = *k_It->second;
                const Enumeration* root = en.m_InstanceOf ? en.m_InstanceOf : &en;
                if (query == CapQuery::Copy)
                {
                    if (root->m_NotCopy)
                    {
                        return k_Shown + " opted out of `Copy` (`!Copy`)";
                    }
                    if (program.m_StrictCapabilityPromises && root->m_PublicSymbol && !root->m_PromisedCopy &&
                        !root->m_PromisedPlain)
                    {
                        return k_Shown + " is a public type without `impl Copy`";
                    }
                    if (en.HasDestructor())
                    {
                        return k_Shown + " defines `drop fn`";
                    }
                }
                else if ((query == CapQuery::Transfer && root->m_NotTransfer) ||
                         (query == CapQuery::Share && root->m_NotShare))
                {
                    return k_Shown + " opted out of `" +
                           std::string(query == CapQuery::Transfer ? "Transfer" : "Share") + "`";
                }
                for (const auto& v : en.m_Variants)
                {
                    for (const auto& f : v.m_Fields)
                    {
                        if (const auto k_W = CapFailingPath(program, f.m_Type, query, seen, depth + 1); !k_W.empty())
                        {
                            return "variant `" + v.m_Name + "." + f.m_Name + ": " + DisplayType(f.m_Type) + "` (" +
                                   k_W + ")";
                        }
                    }
                }
            }
        }
        return k_Shown + " lacks capability";
    }
    case Type::Form::FnPointer:
    case Type::Form::Tuple:
    default:
        return {};
    }
}

auto InterestingOwnershipCaps(const Type& type) -> bool
{
    const Caps k_C = type.Caps();
    return !k_C.m_Copyable || !k_C.m_Transfer || !k_C.m_Share || k_C.m_Borrows || k_C.m_Linear || k_C.m_Cleanup;
}

void AppendCapabilityLines(std::vector<std::string>& lines, const Program& program, const Type& type,
                           bool force = false)
{
    if (!force && !InterestingOwnershipCaps(type))
    {
        return;
    }
    const Caps k_C = type.Caps();
    std::string summary = std::string("Caps: `Copy=") + (k_C.m_Copyable ? "yes" : "no") +
                          "`, `Transfer=" + (k_C.m_Transfer ? "yes" : "no") +
                          "`, `Share=" + (k_C.m_Share ? "yes" : "no") + "`, `Plain=" + (k_C.m_Plain ? "yes" : "no") +
                          "`";
    if (k_C.m_Linear)
    {
        summary += ", `Linear`";
    }
    if (k_C.m_Cleanup)
    {
        summary += ", `Drop`";
    }
    if (k_C.m_Borrows)
    {
        summary += ", `Borrows`";
    }
    lines.push_back(std::move(summary));
    const auto k_AddFail = [&](const char* label, CapQuery q)
    {
        std::set<std::string> seen;
        const std::string k_Why = CapFailingPath(program, type, q, seen);
        if (!k_Why.empty())
        {
            lines.push_back(std::string("!") + label + ": " + k_Why);
        }
    };
    if (!k_C.m_Copyable)
    {
        k_AddFail("Copy", CapQuery::Copy);
    }
    if (!k_C.m_Transfer)
    {
        k_AddFail("Transfer", CapQuery::Transfer);
    }
    if (!k_C.m_Share)
    {
        k_AddFail("Share", CapQuery::Share);
    }
}

auto FormatCapturesLine(const Function& closureFn) -> std::string
{
    if (!closureFn.m_Closure || closureFn.m_ClosureCaptures.empty())
    {
        return {};
    }
    std::string out = "Closure captures: ";
    for (size_t i = 0; i < closureFn.m_ClosureCaptures.size(); ++i)
    {
        const auto& cap = closureFn.m_ClosureCaptures[i];
        const char* mode = cap.m_Moved ? (cap.m_Consumed ? "move, once" : "move")
                           : (cap.m_Reborrow == 2 || cap.m_Assigned || cap.m_Receiver || cap.m_WrittenThrough) ? "&mut"
                                                                                                               : "&";
        if (i > 0)
        {
            out += ", ";
        }
        out += "`" + cap.m_Name + "` (" + mode + ")";
    }
    return out;
}

struct AsyncAwaitSummary
{
    size_t m_AwaitPoints = 0;
    std::vector<std::tuple<std::string, int, const Type*>> m_LiveBindings;
};

auto CollectAsyncLiveVars(const Function& fn) -> AsyncAwaitSummary
{
    AsyncAwaitSummary summary;
    if (!fn.m_AsyncFunction || !fn.m_Body)
    {
        return summary;
    }
    struct BindingSpan
    {
        std::string m_Name;
        int m_Symbol = -1;
        const Type* m_Type = nullptr;
        size_t m_FirstDef = 0;
        size_t m_LastUse = 0;
    };
    std::vector<BindingSpan> bindings;
    std::vector<size_t> awaitPositions;
    bindings.reserve(fn.m_Parameters.size());
    for (const auto& p : fn.m_Parameters)
    {
        bindings.push_back({p.m_Name, p.m_Symbol, &p.m_Type, p.m_Span.m_Start, p.m_Span.m_End});
    }
    struct AsyncCollector
    {
        std::vector<BindingSpan>& m_Bindings;
        std::vector<size_t>& m_AwaitPositions;
        void RecordUse(const std::string& name, int sym, size_t endPos)
        {
            for (auto& mBinding : std::views::reverse(m_Bindings))
            {
                if ((sym >= 0 && mBinding.m_Symbol == sym) || (sym < 0 && mBinding.m_Name == name))
                {
                    mBinding.m_LastUse = std::max(mBinding.m_LastUse, endPos);
                    return;
                }
            }
        }
        void VisitExpr(const Expr& e)
        {
            if (e.m_Kind == Expr::Kind::Await)
            {
                m_AwaitPositions.push_back(e.m_Span.m_Start);
            }
            if (e.m_Kind == Expr::Kind::Name && !e.m_Text.empty())
            {
                RecordUse(e.m_Text, e.m_Symbol, e.m_Span.m_End);
            }
            for (const auto& a : e.m_Args)
            {
                if (a)
                {
                    VisitExpr(*a);
                }
            }
            for (const auto& arm : e.m_Arms)
            {
                if (!arm)
                {
                    continue;
                }
                const size_t k_N = std::min({arm->m_Bindings.size(), arm->m_Symbols.size(), arm->m_Types.size()});
                for (size_t i = 0; i < k_N; ++i)
                {
                    if (arm->m_Symbols[i] >= 0 && !arm->m_Bindings[i].empty() && arm->m_Bindings[i] != "_" &&
                        !arm->m_Bindings[i].starts_with('$'))
                    {
                        m_Bindings.push_back({arm->m_Bindings[i], arm->m_Symbols[i], &arm->m_Types[i],
                                              arm->m_Span.m_Start, arm->m_Span.m_Start});
                    }
                }
                if (arm->m_Guard)
                {
                    VisitExpr(*arm->m_Guard);
                }
                if (arm->m_Body)
                {
                    VisitStmt(*arm->m_Body);
                }
                if (arm->m_Expr)
                {
                    VisitExpr(*arm->m_Expr);
                }
            }
        }
        void VisitStmt(const Stmt& st)
        {
            if ((st.m_Kind == Stmt::Kind::Binding || st.m_Kind == Stmt::Kind::IfLet || st.m_Kind == Stmt::Kind::For) &&
                !st.m_Name.Empty() && !st.m_Name.StartsWith('$'))
            {
                const size_t k_InitUse = st.m_Kind == Stmt::Kind::Binding ? st.m_Span.m_End : st.m_Span.m_Start;
                m_Bindings.push_back({st.m_Name, st.m_Symbol, &st.m_Type, st.m_Span.m_Start, k_InitUse});
            }
            for (const Expr* e : {st.m_Expr.Get(), st.m_Condition.Get(), st.m_Place.Get()})
            {
                if (e)
                {
                    VisitExpr(*e);
                }
            }
            for (const auto& inner : st.m_Statements)
            {
                if (inner)
                {
                    VisitStmt(*inner);
                }
            }
            for (const Stmt* branch : {st.m_Body.Get(), st.m_Otherwise.Get(), st.m_Init.Get(), st.m_Increment.Get()})
            {
                if (branch)
                {
                    VisitStmt(*branch);
                }
            }
        }
    };
    AsyncCollector collector{bindings, awaitPositions};
    collector.VisitStmt(*fn.m_Body);
    summary.m_AwaitPoints = awaitPositions.size();
    for (const auto& b : bindings)
    {
        const bool k_Crosses = std::ranges::any_of(awaitPositions,
                                                   [&](size_t aw)
                                                   {
                                                       return b.m_FirstDef < aw && aw < b.m_LastUse;
                                                   });
        if (k_Crosses)
        {
            summary.m_LiveBindings.emplace_back(b.m_Name, b.m_Symbol, b.m_Type);
        }
    }
    return summary;
}

auto FormatAsyncFrameLine(const Function& fn) -> std::string
{
    if (!fn.m_AsyncFunction)
    {
        return {};
    }
    size_t states = fn.m_AsyncOp ? fn.m_AsyncOp->m_AsyncStates : 0;
    std::vector<std::string> held;
    if (fn.m_AsyncOp && !fn.m_AsyncOp->m_AsyncSlots.empty() && states > 0)
    {
        const Structure& op = *fn.m_AsyncOp;
        for (const auto& slot : op.m_AsyncSlots)
        {
            if (slot.m_Value >= op.m_Fields.size())
            {
                continue;
            }
            const auto& field = op.m_Fields[slot.m_Value];
            const auto k_Dollar = field.m_Name.find('$');
            const std::string_view k_Bare = k_Dollar == std::string::npos
                                                ? std::string_view(field.m_Name)
                                                : std::string_view(field.m_Name).substr(0, k_Dollar);
            if (k_Bare.empty() || k_Bare.starts_with('$'))
            {
                continue;
            }
            held.push_back("`" + std::string(k_Bare) + ": " + DisplayType(field.m_Type) + "`");
        }
    }
    else
    {
        const auto k_Summary = CollectAsyncLiveVars(fn);
        states = k_Summary.m_AwaitPoints;
        for (const auto& [k_Bname, k_Sym, k_Btype] : k_Summary.m_LiveBindings)
        {
            held.push_back("`" + k_Bname + (k_Btype ? ": " + DisplayType(*k_Btype) : std::string()) + "`");
        }
    }
    std::string out =
        "Live across await (" + std::to_string(states) + (states == 1 ? " await point): " : " await points): ");
    if (held.empty())
    {
        out += "none";
    }
    else
    {
        for (size_t i = 0; i < held.size(); ++i)
        {
            if (i > 0)
            {
                out += ", ";
            }
            out += held[i];
        }
    }
    return out;
}

} // namespace

auto OwnershipHoverNotes(const Analysis& analysis, const SymbolReference& found, const std::string& systems)
    -> std::string
{
    if (!analysis.m_Program || found.m_Target.empty())
    {
        return {};
    }
    const Program& program = *analysis.m_Program;
    const Unit* unit = UnitByPath(program, found.m_Target);
    if (!unit)
    {
        return {};
    }
    std::vector<std::string> lines;
    const auto k_MatchesSpan = [&](Span outer)
    {
        return outer.m_Start <= found.m_Declaration.m_Start && found.m_Declaration.m_End <= outer.m_End;
    };
    switch (found.m_Kind)
    {
    case SymbolReference::Kind::Function:
    case SymbolReference::Kind::Method:
    {
        for (const auto& fn : unit->m_Module.m_Functions)
        {
            if (Describe(*unit, fn).m_Declaration.m_Start != found.m_Declaration.m_Start ||
                Describe(*unit, fn).m_Declaration.m_End != found.m_Declaration.m_End)
            {
                continue;
            }
            if (!fn.m_InferredReceiverView.m_Active && fn.m_ExportedReceiverView.m_Active &&
                systems.find("receiver view:") == std::string::npos)
            {
                const std::string k_Formatted = FormatReceiverView(program, fn, fn.m_ExportedReceiverView);
                if (!k_Formatted.empty())
                {
                    lines.push_back("Receiver view: `" + k_Formatted + "`");
                }
            }
            if (fn.m_Result.ContainsBorrow())
            {
                std::vector<std::string> origins;
                const auto k_AppendFields = [&](std::string base)
                {
                    for (const auto& fieldName : fn.m_BorrowFromFields)
                    {
                        base += "." + fieldName;
                    }
                    return base;
                };
                if (!fn.m_BorrowFrom.empty())
                {
                    origins.push_back(k_AppendFields(fn.m_BorrowFrom));
                }
                else if (fn.m_BorrowSource && *fn.m_BorrowSource < fn.m_Parameters.size())
                {
                    origins.push_back(k_AppendFields(fn.m_Parameters[*fn.m_BorrowSource].m_Name));
                }
                for (const auto& more : fn.m_BorrowFromMore)
                {
                    origins.push_back(more);
                }
                if (origins.empty())
                {
                    lines.emplace_back("Borrow origin: static read-only");
                }
                else
                {
                    std::string originLine = "Borrow origin: `from ";
                    for (size_t i = 0; i < origins.size(); ++i)
                    {
                        if (i > 0)
                        {
                            originLine += ", ";
                        }
                        originLine += origins[i];
                    }
                    originLine += '`';
                    lines.push_back(std::move(originLine));
                }
            }
            if (const std::string k_CapLine = FormatCapturesLine(fn); !k_CapLine.empty())
            {
                lines.push_back(k_CapLine);
            }
            if (const std::string k_AsyncLine = FormatAsyncFrameLine(fn); !k_AsyncLine.empty())
            {
                lines.push_back(k_AsyncLine);
            }
            if (fn.m_Result.m_Form == Type::Form::Owner && fn.m_Result.m_Element)
            {
                lines.push_back("Allocation: returns heap-allocated `own " + DisplayType(*fn.m_Result.m_Element) + "`");
            }
            else if (!fn.m_PublicSymbol)
            {
                const auto k_Card = Doc::DeriveContract(program, *unit, fn);
                if (k_Card.m_Alloc != Doc::ContractLevel::No)
                {
                    lines.push_back(std::string("Allocation: alloc=") + Doc::ContractLevelName(k_Card.m_Alloc));
                }
            }
            break;
        }
        break;
    }
    case SymbolReference::Kind::Structure:
        for (const auto& st : unit->m_Module.m_Structures)
        {
            if (!k_MatchesSpan(st.m_Span))
            {
                continue;
            }
            if (!st.m_Poisoned && !st.m_Placeholder)
            {
                if (st.m_Closure)
                {
                    if (const std::string k_CapLine = FormatCapturesLine(*st.m_Closure); !k_CapLine.empty())
                    {
                        lines.push_back(k_CapLine);
                    }
                }
                AppendCapabilityLines(lines, program, st.m_Type, true);
            }
            break;
        }
        break;
    case SymbolReference::Kind::Enumeration:
        for (const auto& en : unit->m_Module.m_Enumerations)
        {
            if (!k_MatchesSpan(en.m_Span))
            {
                continue;
            }
            if (!en.m_Poisoned && !en.m_Placeholder)
            {
                AppendCapabilityLines(lines, program, en.m_Type, true);
            }
            break;
        }
        break;
    case SymbolReference::Kind::Field:
        for (const auto& st : unit->m_Module.m_Structures)
        {
            if (!k_MatchesSpan(st.m_Span))
            {
                continue;
            }
            for (const auto& field : st.m_Fields)
            {
                if (field.m_Span.m_Start <= found.m_Declaration.m_Start &&
                    found.m_Declaration.m_End <= field.m_Span.m_End)
                {
                    AppendCapabilityLines(lines, program, field.m_Type);
                    if (field.m_Type.m_Form == Type::Form::Owner && field.m_Type.m_Element)
                    {
                        lines.push_back("Allocation: owns heap `own " + DisplayType(*field.m_Type.m_Element) + "`");
                    }
                    break;
                }
            }
            break;
        }
        break;
    case SymbolReference::Kind::Constant:
        for (const auto& constant : unit->m_Module.m_Constants)
        {
            if (k_MatchesSpan(constant.m_Span) && !constant.m_Poisoned && constant.m_Expr)
            {
                AppendCapabilityLines(lines, program, constant.m_Expr->m_Type);
                break;
            }
        }
        break;
    case SymbolReference::Kind::Local:
    {
        if (const auto k_Info = FindLocalBinding(unit->m_Module, unit->m_Source->m_Text, found.m_Declaration);
            k_Info && k_Info->m_Type)
        {
            const Type& localType = *k_Info->m_Type;
            if (localType.m_Form == Type::Form::Owner && localType.m_Element)
            {
                lines.push_back("Allocation: owns heap `own " + DisplayType(*localType.m_Element) + "`");
            }
            const Function* closureFn = ClosureFromExpr(program, unit->m_Module, k_Info->m_Initializer);
            if (!closureFn && localType.m_Form == Type::Form::Named && program.m_Structures)
            {
                if (const auto k_St = program.m_Structures->find(localType.m_Name); k_St != program.m_Structures->end())
                {
                    closureFn = k_St->second->m_Closure;
                }
            }
            if (closureFn)
            {
                if (const std::string k_CapLine = FormatCapturesLine(*closureFn); !k_CapLine.empty())
                {
                    lines.push_back(k_CapLine);
                }
                else
                {
                    lines.emplace_back("Closure captures: none");
                }
            }
            if (k_Info->m_Fn && k_Info->m_Fn->m_AsyncFunction)
            {
                size_t states = k_Info->m_Fn->m_AsyncOp ? k_Info->m_Fn->m_AsyncOp->m_AsyncStates : 0;
                bool live = false;
                if (states > 0 && k_Info->m_Fn->m_AsyncOp && !k_Info->m_Fn->m_AsyncOp->m_AsyncSlots.empty() &&
                    k_Info->m_Symbol >= 0)
                {
                    live = std::ranges::any_of(k_Info->m_Fn->m_AsyncOp->m_AsyncSlots,
                                               [&](const Structure::AsyncSlot& slot)
                                               {
                                                   return slot.m_Symbol == k_Info->m_Symbol;
                                               });
                }
                else
                {
                    const auto k_Summary = CollectAsyncLiveVars(*k_Info->m_Fn);
                    states = k_Summary.m_AwaitPoints;
                    live = std::ranges::any_of(k_Summary.m_LiveBindings,
                                               [&](const auto& entry)
                                               {
                                                   const auto& [bname, bsym, bt] = entry;
                                                   return (k_Info->m_Symbol >= 0 && bsym == k_Info->m_Symbol) ||
                                                          (k_Info->m_Symbol < 0 && !k_Info->m_Name.empty() &&
                                                           bname == k_Info->m_Name);
                                               });
                }
                if (states > 0)
                {
                    lines.push_back(std::string("Across await: ") +
                                    (live ? "live in async frame (" + std::to_string(states) +
                                                (states == 1 ? " await point)" : " await points)")
                                          : "not stored across await"));
                }
            }
            AppendCapabilityLines(lines, program, localType);
        }
        break;
    }
    case SymbolReference::Kind::Variant:
    case SymbolReference::Kind::Module:
    case SymbolReference::Kind::Alias:
    default:
        break;
    }
    std::string out;
    for (size_t i = 0; i < lines.size(); ++i)
    {
        if (i > 0)
        {
            out += '\n';
        }
        out += lines[i];
    }
    return out;
}

} // namespace Agni::Lsp
