#include "lint/LocalUses.hpp"

#include <algorithm>

#include "lint/SourceIndex.hpp"
#include "model/Ast.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

void CollectUsedSymbolsStmt(const Stmt* st, LocalUses& used)
{
    if (!st)
    {
        return;
    }
    if (used.m_TrackMutations && st->m_Kind == Stmt::Kind::Assign && st->m_Place &&
        st->m_Place->m_Kind == Expr::Kind::Name && st->m_Place->m_Symbol >= 0)
    {
        used.m_Symbols[st->m_Place->m_Symbol].m_NeedsMutability = true;
    }
    CollectUsedSymbolsExpr(st->m_Expr.Get(), used);
    CollectUsedSymbolsExpr(st->m_Condition.Get(), used);
    CollectUsedSymbolsExpr(st->m_Place.Get(), used);
    CollectUsedSymbolsStmt(st->m_Init.Get(), used);
    CollectUsedSymbolsStmt(st->m_Increment.Get(), used);
    CollectUsedSymbolsStmt(st->m_Body.Get(), used);
    CollectUsedSymbolsStmt(st->m_Otherwise.Get(), used);
    for (const auto& s : st->m_Statements)
    {
        CollectUsedSymbolsStmt(s.Get(), used);
    }
}

void CollectUsedSymbolsExpr(const Expr* e, LocalUses& used)
{
    if (!e)
    {
        return;
    }
    if (e->m_Kind == Expr::Kind::Name && e->m_Symbol >= 0)
    {
        auto& last = used.m_Symbols[e->m_Symbol].m_Last;
        last = std::max(last, e->m_Span.m_End);
    }
    if (used.m_TrackMutations &&
        (e->m_Kind == Expr::Kind::Borrow || e->m_Kind == Expr::Kind::RawAddress ||
         e->m_Kind == Expr::Kind::MethodCall) &&
        !e->m_Args.empty())
    {
        const auto& place = *e->m_Args.front();
        if (place.m_Kind == Expr::Kind::Name && place.m_Symbol >= 0)
        {
            used.m_Symbols[place.m_Symbol].m_NeedsMutability = true;
        }
    }
    if (e->m_Count)
    {
        CollectUsedSymbolsExpr(e->m_Count.get(), used);
    }
    if (e->m_UpdateBase)
    {
        CollectUsedSymbolsExpr(e->m_UpdateBase.Get(), used);
    }
    for (const auto& a : e->m_Args)
    {
        CollectUsedSymbolsExpr(a.Get(), used);
    }
    for (const auto& arm : e->m_Arms)
    {
        CollectUsedSymbolsExpr(arm->m_Guard.Get(), used);
        CollectUsedSymbolsExpr(arm->m_Expr.Get(), used);
        CollectUsedSymbolsStmt(arm->m_Body.Get(), used);
    }
}

auto ConditionGatedBlock(const Source& source, const Stmt& st) -> bool
{
    return st.m_Kind == Stmt::Kind::Block && st.m_Span.m_Start < source.m_Text.size() &&
           source.m_Text[st.m_Span.m_Start] == '@';
}

auto StmtTerminates(const Source& source, const Stmt& st) -> bool
{
    switch (st.m_Kind)
    {
    case Stmt::Kind::Return:
    case Stmt::Kind::Break:
    case Stmt::Kind::Continue:
        return true;
    case Stmt::Kind::Block:
        if (st.m_RangeFor || st.m_ForIn || ConditionGatedBlock(source, st))
        {
            return false;
        }
        return std::ranges::any_of(st.m_Statements,
                                   [&](const S& inner)
                                   {
                                       return inner && StmtTerminates(source, *inner);
                                   });
    case Stmt::Kind::If:
        return st.m_Body && st.m_Otherwise && StmtTerminates(source, *st.m_Body) &&
               StmtTerminates(source, *st.m_Otherwise);
    case Stmt::Kind::Expression:
    case Stmt::Kind::Discard:
    case Stmt::Kind::Binding:
    case Stmt::Kind::Assign:
    case Stmt::Kind::Match:
        return st.m_Expr && st.m_Expr->m_Terminates;
    case Stmt::Kind::IfLet:
    case Stmt::Kind::While:
    case Stmt::Kind::For:
    case Stmt::Kind::Defer:
    case Stmt::Kind::ConstFor:
        return false;
    }
    return false;
}

void AddPatternBindingSpans(const Source& source, const MatchArm& arm, std::string_view name, Span& outSpan)
{
    // Pattern bindings lie between `arm.span.start` and `=>` inside `arm.span`.
    Span search = arm.m_Span;
    if (search.m_End <= source.m_Text.size() && search.m_Start < search.m_End)
    {
        const std::string_view k_Text = source.m_Text;
        const size_t k_Arrow = k_Text.find("=>", search.m_Start);
        if (k_Arrow != std::string_view::npos && k_Arrow < search.m_End)
        {
            search.m_End = k_Arrow;
        }
    }
    outSpan = FindIdentSpan(source, search, name);
}

auto LiteralBound(const Expr& e) -> bool
{
    if (e.m_Kind == Expr::Kind::Unary && e.m_Text == "-" && e.m_Args.size() == 1)
    {
        return LiteralBound(*e.m_Args[0]);
    }
    return e.m_Kind == Expr::Kind::Integer && e.m_Literal == Expr::Literal::Number;
}

// The local a place expression is rooted at (`xs`, `s.items`, `*p`), else
// nullptr.
auto RootName(const Expr* e) -> const Expr*
{
    while (e)
    {
        if (e->m_Kind == Expr::Kind::Name)
        {
            return e;
        }
        if ((e->m_Kind == Expr::Kind::Member || e->m_Kind == Expr::Kind::Dereference ||
             e->m_Kind == Expr::Kind::Borrow || e->m_Kind == Expr::Kind::Index || e->m_Kind == Expr::Kind::Length ||
             e->m_Kind == Expr::Kind::PlaceValue) &&
            !e->m_Args.empty())
        {
            e = e->m_Args[0].Get();
            continue;
        }
        return nullptr;
    }
    return nullptr;
}

// The local a non-literal simple bound reads (`n`, `s.n`, `xs.len()`,
// `b.len()`), else nullptr. A len call is rooted at its first argument, not at
// the call itself.
auto BoundRoot(const Expr& e) -> const Expr*
{
    if (e.m_Kind == Expr::Kind::Name || e.m_Kind == Expr::Kind::Member)
    {
        return RootName(&e);
    }
    const bool k_Len =
        e.m_Kind == Expr::Kind::Length || ((e.m_Kind == Expr::Kind::Call || e.m_Kind == Expr::Kind::MethodCall) &&
                                           (e.m_Text == "len" || e.m_Text.ends_with(".len")) && e.m_Args.size() == 1);
    return k_Len && !e.m_Args.empty() ? RootName(e.m_Args[0].Get()) : nullptr;
}

// A bound the range form may evaluate once instead of per test: a literal, a
// local / field read, or a `len()` of one. Returns the root local name ("" for
// a literal), nullopt otherwise.
auto SimpleBound(const Expr& e) -> std::optional<std::string>
{
    if (LiteralBound(e))
    {
        return std::string{};
    }
    const auto* root = BoundRoot(e);
    return root ? std::optional<std::string>{root->m_Text} : std::nullopt;
}

void Touched::Add(const struct Expr* place)
{
    if (const auto* root = RootName(place))
    {
        m_Names.push_back(root->m_Text);
    }
}

auto Touched::Has(std::string_view name) const -> bool
{
    for (const auto& n : m_Names)
    {
        if (n == name)
        {
            return true;
        }
    }
    return false;
}

void Touched::Expr(const struct Expr* e)
{
    if (!e)
    {
        return;
    }
    if (e->m_Kind == Expr::Kind::Call || e->m_Kind == Expr::Kind::MethodCall)
    {
        m_Calls = true;
    }
    if ((e->m_Kind == Expr::Kind::Borrow && e->m_Text.starts_with("&mut")) ||
        (e->m_Kind == Expr::Kind::RawAddress && e->m_Text == "&raw mut") ||
        (e->m_Kind == Expr::Kind::MethodCall && !e->m_Args.empty()))
    {
        Add(e->m_Args[0].Get());
    }
    for (const auto& a : e->m_Args)
    {
        Expr(a.Get());
    }
    for (const auto& arm : e->m_Arms)
    {
        Expr(arm->m_Guard.Get());
        Expr(arm->m_Expr.Get());
        Stmt(arm->m_Body.Get());
    }
}

void Touched::Stmt(const struct Stmt* st)
{
    if (!st)
    {
        return;
    }
    if (st->m_Kind == Stmt::Kind::Assign)
    {
        Add(st->m_Place.Get());
    }
    Expr(st->m_Expr.Get());
    Expr(st->m_Condition.Get());
    Expr(st->m_Place.Get());
    for (const auto& s : st->m_Statements)
    {
        Stmt(s.Get());
    }
    Stmt(st->m_Body.Get());
    Stmt(st->m_Otherwise.Get());
    Stmt(st->m_Init.Get());
    Stmt(st->m_Increment.Get());
}

auto MergeInactiveSpans(const std::vector<Span>& spans) -> std::vector<Span>
{
    std::vector<Span> out;
    out.reserve(spans.size());
    for (const Span k_S : spans)
    {
        if (k_S.m_Start < k_S.m_End)
        {
            out.push_back(k_S);
        }
    }
    std::ranges::sort(out,
                      [](Span a, Span b)
                      {
                          return a.m_Start < b.m_Start;
                      });
    size_t write = 0;
    for (const Span k_S : out)
    {
        if (write == 0 || k_S.m_Start > out[write - 1].m_End)
        {
            out[write++] = k_S;
        }
        else if (k_S.m_End > out[write - 1].m_End)
        {
            out[write - 1].m_End = k_S.m_End;
        }
    }
    out.resize(write);
    return out;
}

} // namespace Agni
