#include "sema/body/ClosureScan.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "model/Ast.hpp"
#include "model/Function.hpp"

namespace Agni
{

namespace
{
class ClosureScanner
{
public:
    ClosureScanner(Function& function, std::vector<std::string>& rebound, const NestedClosureLookup& nested)
        : m_Function(function), m_Rebound(rebound), m_Nested(nested)
    {
    }
    void Scan()
    {
        if (!m_Function.m_Closure || !m_Function.m_Body)
        {
            return;
        }
        // d4 (D751): every `[move x]` entry is a capture, used in the body or not
        // (the env owns and drops it). Explicit `[move x]` always captures the whole root.
        for (const auto& name : m_Function.m_ClosureMoves)
        {
            if (auto* c = Capture(name, false, true))
            {
                c->m_Moved = true;
            }
        }
        Statement(m_Function.m_Body.Get());
        // A callee the closure itself binds (a fn-typed parameter, capture or local
        // spelled like a module fn) is not that module fn: `$param.f` / `$outer.f`
        // resolve by the binding's `fn(..)` type in `passes_mutably`, a body local
        // is unknown (empty).
        for (auto& c : m_Function.m_ClosureCaptures)
        {
            for (auto& slot : c.m_Passed)
            {
                auto& callee = slot.first;
                if (std::ranges::find(m_Rebound, callee) != m_Rebound.end())
                {
                    callee.clear();
                }
                else if (std::ranges::any_of(m_Function.m_Parameters,
                                             [&](const auto& p)
                                             {
                                                 return p.m_Name == callee;
                                             }))
                {
                    callee.insert(0, "$param.");
                }
                else if (std::ranges::find(m_Function.m_ClosureOuter, callee) != m_Function.m_ClosureOuter.end())
                {
                    callee.insert(0, "$outer.");
                }
            }
        }
        std::erase_if(m_Function.m_ClosureCaptures,
                      [&](const Function::Capture& c)
                      {
                          const auto k_Path = c.CapturePath();
                          const auto k_Root = c.RootName();
                          return std::ranges::find(m_MergedOnly, k_Path) != m_MergedOnly.end() &&
                                 std::ranges::find(m_Rebound, k_Root) != m_Rebound.end();
                      });
    }

private:
    static auto HasValidProjectionPath(std::string_view path) -> bool
    {
        if (path.empty() || path.front() == '.' || path.back() == '.')
        {
            return false;
        }
        return path.find("..") == std::string_view::npos;
    }
    static auto SanitizeCaptureName(std::string_view path) -> std::string
    {
        std::string out(path);
        std::ranges::replace(out, '.', '$');
        return out;
    }
    static auto ExtractMemberPath(const Expr* expr, std::string& out) -> bool
    {
        if (!expr)
        {
            return false;
        }
        std::vector<std::string_view> suffix;
        const Expr* cur = expr;
        while (cur && cur->m_Kind == Expr::Kind::Member && !cur->m_Args.empty())
        {
            if (cur->m_Text.empty())
            {
                return false;
            }
            suffix.push_back(cur->m_Text);
            cur = cur->m_Args[0].Get();
        }
        if (!cur || cur->m_Kind != Expr::Kind::Name || !HasValidProjectionPath(cur->m_Text))
        {
            return false;
        }
        out = cur->m_Text;
        for (auto it = suffix.rbegin(); it != suffix.rend(); ++it)
        {
            out.push_back('.');
            out.append(*it);
        }
        return true;
    }
    auto Capture(std::string_view text, bool viaMerge = false, bool forceRoot = false) -> Function::Capture*
    {
        const auto k_Root = text.substr(0, text.find('.'));
        if (std::ranges::find(m_Function.m_ClosureOuter, k_Root) == m_Function.m_ClosureOuter.end())
        {
            return nullptr;
        }
        for (const auto& p : m_Function.m_Parameters)
        {
            if (p.m_Name == k_Root)
            {
                return nullptr;
            }
        }
        const bool k_RootMoved =
            std::ranges::find(m_Function.m_ClosureMoves, k_Root) != m_Function.m_ClosureMoves.end();
        const std::string_view k_Path = (forceRoot || k_RootMoved || !HasValidProjectionPath(text)) ? k_Root : text;
        for (auto& c : m_Function.m_ClosureCaptures)
        {
            if (c.CapturePath() == k_Path)
            {
                if (!viaMerge)
                {
                    std::erase(m_MergedOnly, k_Path);
                }
                return &c;
            }
        }
        if (viaMerge)
        {
            m_MergedOnly.emplace_back(k_Path);
        }
        Function::Capture made;
        if (k_Path == k_Root)
        {
            made.m_Name = std::string(k_Root);
        }
        else
        {
            made.m_Name = SanitizeCaptureName(k_Path);
            made.m_Path = std::string(k_Path);
        }
        m_Function.m_ClosureCaptures.push_back(std::move(made));
        return &m_Function.m_ClosureCaptures.back();
    }
    void PlaceRoot(const Expr* place)
    {
        bool deref = false;
        bool wroteThrough = false;
        std::vector<std::string_view> suffix;
        while (place &&
               (place->m_Kind == Expr::Kind::Member || place->m_Kind == Expr::Kind::Index ||
                place->m_Kind == Expr::Kind::Dereference) &&
               !place->m_Args.empty())
        {
            if (place->m_Kind == Expr::Kind::Member && !place->m_Text.empty())
            {
                suffix.push_back(place->m_Text);
            }
            else
            {
                // Dereference or Index stops field projection at the base below it
                // (e.g. `(*pair).b` -> `pair`, `(*pair.b).items` -> `pair.b`, `pair.b[i]` -> `pair.b`).
                suffix.clear();
                wroteThrough = true;
            }
            deref = deref || place->m_Kind == Expr::Kind::Dereference;
            place = place->m_Args[0].Get();
        }
        if (place && place->m_Kind == Expr::Kind::Name)
        {
            std::string path = place->m_Text;
            for (auto it = suffix.rbegin(); it != suffix.rend(); ++it)
            {
                path.push_back('.');
                path.append(*it);
            }
            if (auto* c = Capture(path))
            {
                // d3 slice 4: `*x = v` / `x[i] = v` (or a sub-path collapsed onto an
                // ancestor) write through the capture; assigning the captured path
                // itself (`x = v` / `pair.r = v`) sets `m_Assigned`.
                const bool k_Collapsed = c->CapturePath() != path;
                c->m_WrittenThrough = c->m_WrittenThrough || wroteThrough || k_Collapsed;
                c->m_Assigned = c->m_Assigned || (!deref && !k_Collapsed);
            }
        }
    }
    void Expression(const Expr* e)
    {
        if (!e)
        {
            return;
        }
        if (e->m_Kind == Expr::Kind::Name && e->m_Text.starts_with("$closure"))
        {
            if (const auto* g = m_Nested(e->m_Text); g && g != &m_Function)
            {
                for (const auto& gc : g->m_ClosureCaptures)
                {
                    const auto k_GcPath = gc.CapturePath();
                    if (auto* c = Capture(k_GcPath, true))
                    {
                        const bool k_Collapsed = c->CapturePath() != k_GcPath;
                        c->m_Receiver = c->m_Receiver || gc.m_Receiver;
                        c->m_WrittenThrough = c->m_WrittenThrough || gc.m_WrittenThrough;
                        // d4 slice 3 (D753): an inner `[move x]` moves x out of this env.
                        c->m_Consumed = c->m_Consumed || gc.m_Moved;
                        if (k_Collapsed)
                        {
                            c->m_WrittenThrough = c->m_WrittenThrough || gc.m_Assigned || !gc.m_Passed.empty();
                            if (gc.m_Called || !gc.m_Methods.empty())
                            {
                                c->m_Receiver = true;
                                c->m_WrittenThrough = true;
                            }
                        }
                        else
                        {
                            c->m_Assigned = c->m_Assigned || gc.m_Assigned;
                            c->m_Called = c->m_Called || gc.m_Called;
                            c->m_Methods.insert(c->m_Methods.end(), gc.m_Methods.begin(), gc.m_Methods.end());
                            c->m_Passed.insert(c->m_Passed.end(), gc.m_Passed.begin(), gc.m_Passed.end());
                        }
                    }
                }
            }
        }
        else if (e->m_Kind == Expr::Kind::Name)
        {
            Capture(e->m_Text);
        }
        else if (e->m_Kind == Expr::Kind::Member)
        {
            std::string memberPath;
            if (ExtractMemberPath(e, memberPath))
            {
                Capture(memberPath);
                return;
            }
        }
        else if (e->m_Kind == Expr::Kind::Call && !e->m_Text.empty())
        {
            const auto k_LastDot = e->m_Text.rfind('.');
            if (k_LastDot == std::string::npos)
            {
                if (auto* c = Capture(e->m_Text))
                {
                    c->m_Called = true;
                }
            }
            else
            {
                const auto k_RecvPath = std::string_view(e->m_Text).substr(0, k_LastDot);
                if (auto* c = Capture(k_RecvPath))
                {
                    if (c->CapturePath() != k_RecvPath)
                    {
                        c->m_Receiver = true;
                        c->m_WrittenThrough = true;
                    }
                    else
                    {
                        c->m_Methods.push_back(e->m_Text.substr(k_LastDot + 1));
                    }
                }
            }
            if (k_LastDot == std::string::npos)
            {
                for (size_t i = 0; i < e->m_Args.size(); ++i)
                {
                    const Expr* arg = e->m_Args[i].Get();
                    if (arg && arg->m_Kind == Expr::Kind::Name)
                    {
                        if (auto* c = Capture(arg->m_Text))
                        {
                            if (c->CapturePath() != arg->m_Text)
                            {
                                c->m_WrittenThrough = true;
                            }
                            else
                            {
                                c->m_Passed.emplace_back(e->m_Text, i);
                            }
                        }
                    }
                }
            }
        }
        else if (e->m_Kind == Expr::Kind::MethodCall && !e->m_Args.empty())
        {
            std::string receiverPath;
            if (ExtractMemberPath(e->m_Args[0].Get(), receiverPath))
            {
                if (auto* c = Capture(receiverPath))
                {
                    if (c->CapturePath() != receiverPath)
                    {
                        c->m_Receiver = true;
                        c->m_WrittenThrough = true;
                    }
                    else
                    {
                        c->m_Methods.push_back(e->m_Text);
                    }
                }
                for (size_t i = 1; i < e->m_Args.size(); ++i)
                {
                    Expression(e->m_Args[i].Get());
                }
                return;
            }
        }
        else if (e->m_Kind == Expr::Kind::Borrow && e->m_Text == "&mut" && !e->m_Args.empty())
        {
            PlaceRoot(e->m_Args[0].Get());
        }
        else if (e->m_Kind == Expr::Kind::Move && !e->m_Args.empty() && e->m_Args[0])
        {
            std::string movePath;
            if (ExtractMemberPath(e->m_Args[0].Get(), movePath))
            {
                // d4 (D751): `move x` / `move x.f` on a capture consumes it (FnOnce when
                // moved).
                if (auto* c = Capture(movePath))
                {
                    c->m_Consumed = true;
                }
                return;
            }
        }
        for (const auto& a : e->m_Args)
        {
            Expression(a.Get());
        }
        if (e->m_UpdateBase)
        {
            Expression(e->m_UpdateBase.Get());
        }
        for (const auto& arm : e->m_Arms)
        {
            Expression(arm->m_Guard.Get());
            Expression(arm->m_Expr.Get());
            for (const auto& b : arm->m_Bindings)
            {
                m_Rebound.push_back(b);
            }
            Statement(arm->m_Body.Get());
        }
    }
    void Statement(const Stmt* st)
    {
        if (!st)
        {
            return;
        }
        if (st->m_Kind == Stmt::Kind::Assign)
        {
            PlaceRoot(st->m_Place.Get());
        }
        if (st->m_Kind == Stmt::Kind::Binding || st->m_Kind == Stmt::Kind::For || st->m_Kind == Stmt::Kind::ConstFor ||
            st->m_Kind == Stmt::Kind::IfLet)
        {
            m_Rebound.push_back(st->m_Name);
        }
        Expression(st->m_Expr.Get());
        Expression(st->m_Condition.Get());
        Expression(st->m_Place.Get());
        for (const auto& child : st->m_Statements)
        {
            Statement(child.Get());
        }
        Statement(st->m_Body.Get());
        Statement(st->m_Otherwise.Get());
        Statement(st->m_Init.Get());
        Statement(st->m_Increment.Get());
    }
    Function& m_Function;
    std::vector<std::string>& m_Rebound;
    const NestedClosureLookup& m_Nested;
    // Captures that come only from a nested literal's merge: when this body
    // rebinds the name, the inner use may be this closure's own local, so the
    // capture is dropped after the scan (closure_value::source_of then finds the
    // local, or refuses a real outer use).

    std::vector<std::string> m_MergedOnly;
};
} // namespace

void ScanClosure(Function& function, std::vector<std::string>& rebound, const NestedClosureLookup& nested)
{
    ClosureScanner(function, rebound, nested).Scan();
}

} // namespace Agni
