#include "sema/body/ClosureRewrite.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"

namespace Agni
{

namespace
{
// R4d d3: rewrites each captured `x` in a closure body to `*$env.x` (`x.f` /
// `x.m(..)` to
// `$env.x.f` / `$env.x.m(..)`, which read through the field's reference;
// `x(..)` calls
// `(*$env.x)(..)`).

class ClosureRewriter
{
public:
    ClosureRewriter(Function& function, Structure& env, const Type* output, const ClosureFieldLookup& lookup)
        : m_Function(function), m_Env(env), m_Output(output), m_Lookup(lookup)
    {
    }
    void Rewrite()
    {
        Statement(m_Function.m_Body);
    }

private:
    struct CaptureMatch
    {
        Function::Capture* m_Capture = nullptr;
        std::string_view m_Rest;
    };
    static auto IsPathPrefix(std::string_view path, std::string_view prefix) -> bool
    {
        if (path.size() < prefix.size() || !path.starts_with(prefix))
        {
            return false;
        }
        return path.size() == prefix.size() || path[prefix.size()] == '.';
    }
    static auto ExtractMemberChain(const Expr* expr, std::string& outPath) -> bool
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
        if (!cur || cur->m_Kind != Expr::Kind::Name || cur->m_Text.empty())
        {
            return false;
        }
        outPath = cur->m_Text;
        for (auto it = suffix.rbegin(); it != suffix.rend(); ++it)
        {
            outPath.push_back('.');
            outPath.append(*it);
        }
        return true;
    }
    [[nodiscard]]
    auto FindCapture(std::string_view text) const -> CaptureMatch
    {
        CaptureMatch best;
        size_t bestLen = 0;
        for (auto& c : m_Function.m_ClosureCaptures)
        {
            const auto k_Path = c.CapturePath();
            if (IsPathPrefix(text, k_Path) && k_Path.size() > bestLen)
            {
                bestLen = k_Path.size();
                best.m_Capture = &c;
                best.m_Rest = text.size() > k_Path.size() ? text.substr(k_Path.size() + 1) : std::string_view{};
            }
        }
        return best;
    }

    // The environment parameter must be by value before we check a body that
    // returns an owned capture. Only a noncopyable projection consumes it. A
    // closure returning x.id from an owned x can still be called repeatedly when
    // id is Copy.

    void ReturnedCapture(const Expr& value, CaptureMatch match)
    {
        std::string fullPath;
        if (value.m_Kind == Expr::Kind::Member)
        {
            if (!ExtractMemberChain(&value, fullPath))
            {
                return;
            }
            match = FindCapture(fullPath);
        }
        else if (value.m_Kind != Expr::Kind::Name)
        {
            return;
        }
        auto* capture = match.m_Capture;
        if (!capture || !capture->m_Moved || capture->m_Consumed)
        {
            return;
        }
        const auto k_Index = static_cast<size_t>(capture - m_Function.m_ClosureCaptures.data());
        const Type* type = &m_Env.m_Fields[k_Index].m_Type;
        if (type->Copyable())
        {
            return;
        }
        const auto k_Project = [&](std::string_view name)
        {
            if (type->Reference() || type->m_Form == Type::Form::Owner)
            {
                return false;
            }

            type = m_Lookup(*type, std::string(name), value.m_Span);
            return type != nullptr;
        };
        std::string_view rest = match.m_Rest;
        while (!rest.empty())
        {
            const auto k_Dot = rest.find('.');
            const auto k_Seg = k_Dot == std::string_view::npos ? rest : rest.substr(0, k_Dot);
            if (!k_Project(k_Seg))
            {
                return;
            }
            rest = k_Dot == std::string_view::npos ? std::string_view{} : rest.substr(k_Dot + 1);
        }
        if (!type->Copyable())
        {
            capture->m_Consumed = true;
            m_Env.m_ClosureOnce = true;
        }
    }

    static auto EnvRead(const std::string& name, Span span, const Function::Capture& capture) -> E
    {
        auto field = MakeExpr();
        field->m_Kind = Expr::Kind::Name;
        field->m_Text = "$env." + name;
        field->m_Span = span;
        if (capture.m_ByCopy)
        {
            return field;
        }
        auto deref = MakeExpr();
        deref->m_Kind = Expr::Kind::Dereference;
        deref->m_Text = "*";
        deref->m_Span = span;
        deref->m_Args.push_back(std::move(field));
        return deref;
    }
    static auto EnvMemberChain(const std::string& name, std::string_view rest, Span span,
                               const Function::Capture& capture) -> E
    {
        auto cur = EnvRead(name, span, capture);
        while (!rest.empty())
        {
            const auto k_Dot = rest.find('.');
            const auto k_Seg = k_Dot == std::string_view::npos ? rest : rest.substr(0, k_Dot);
            auto member = MakeExpr();
            member->m_Kind = Expr::Kind::Member;
            member->m_Text = std::string(k_Seg);
            member->m_Span = span;
            member->m_Args.push_back(std::move(cur));
            cur = std::move(member);
            rest = k_Dot == std::string_view::npos ? std::string_view{} : rest.substr(k_Dot + 1);
        }
        return cur;
    }
    void Expression(E& e, const Type* returning = nullptr)
    {
        if (!e)
        {
            return;
        }

        const Type* payload = nullptr;
        const CaptureMatch k_Match =
            (e->m_Kind == Expr::Kind::Name || (e->m_Kind == Expr::Kind::Call && !e->m_Text.empty()))
                ? FindCapture(e->m_Text)
                : CaptureMatch{};
        const auto* capture = k_Match.m_Capture;
        if (returning && !m_Env.m_ClosureOnce)
        {
            ReturnedCapture(*e, k_Match);
            // Only result contexts turn an unqualified ok/err into a constructor.
            if (e->m_Kind == Expr::Kind::Call && (e->m_Text == "ok" || e->m_Text == "err"))
            {
                const Type* target = returning;
                while (target->m_Form == Type::Form::Optional)
                {
                    target = target->m_Element.get();
                }
                if (target->m_Form == Type::Form::Result)
                {
                    payload = e->m_Text == "ok" ? target->m_Element.get() : target->m_Error.get();
                }
            }
        }
        if (e->m_Kind == Expr::Kind::Call)
        {
            // H4.6: `g(x)` with an exclusive `&mut T` capture x -> `g(&mut *$env.x)`
            // (a reborrow; `$env.x` itself would copy the field's `&mut` out = a
            // move).
            for (auto& a : e->m_Args)
            {
                if (!a || a->m_Kind != Expr::Kind::Name)
                {
                    continue;
                }
                const CaptureMatch k_ArgMatch = FindCapture(a->m_Text);
                if (k_ArgMatch.m_Capture && k_ArgMatch.m_Rest.empty() && k_ArgMatch.m_Capture->m_Reborrow == 2)
                {
                    auto place = MakeExpr();
                    place->m_Kind = Expr::Kind::Dereference;
                    place->m_Text = "*";
                    place->m_Span = a->m_Span;
                    place->m_Args.push_back(EnvRead(k_ArgMatch.m_Capture->m_Name, a->m_Span, *k_ArgMatch.m_Capture));
                    auto borrow = MakeExpr();
                    borrow->m_Kind = Expr::Kind::Borrow;
                    borrow->m_Text = "&mut";
                    borrow->m_Span = a->m_Span;
                    borrow->m_Args.push_back(std::move(place));
                    a = std::move(borrow);
                }
            }
        }
        if (e->m_Kind == Expr::Kind::Name && capture)
        {
            if (!k_Match.m_Rest.empty())
            {
                e->m_Text = "$env." + capture->m_Name + "." + std::string(k_Match.m_Rest);
            }
            else
            {
                e = EnvRead(capture->m_Name, e->m_Span, *capture);
                return;
            }
        }
        else if (e->m_Kind == Expr::Kind::Member)
        {
            std::string memberPath;
            if (ExtractMemberChain(e.Get(), memberPath))
            {
                const CaptureMatch k_MemMatch = FindCapture(memberPath);
                if (k_MemMatch.m_Capture && (k_MemMatch.m_Rest.empty() || !k_MemMatch.m_Capture->m_Path.empty()))
                {
                    e = EnvMemberChain(k_MemMatch.m_Capture->m_Name, k_MemMatch.m_Rest, e->m_Span,
                                       *k_MemMatch.m_Capture);
                    return;
                }
            }
        }
        else if (e->m_Kind == Expr::Kind::Call && !e->m_Text.empty() && capture)
        {
            const bool k_SingleSegment = !k_Match.m_Rest.empty() && k_Match.m_Rest.find('.') == std::string_view::npos;
            if (k_SingleSegment && capture->m_Reborrow == 2)
            {
                // d3 slice 4: `x.m(..)` on an exclusive `&mut T` capture ->
                // `(*$env.x).m(..)` (the field's `&mut` reborrows; copying it out would
                // move it).
                auto field = MakeExpr();
                field->m_Kind = Expr::Kind::Name;
                field->m_Text = "$env." + capture->m_Name;
                field->m_Span = e->m_Span;
                auto deref = MakeExpr();
                deref->m_Kind = Expr::Kind::Dereference;
                deref->m_Text = "*";
                deref->m_Span = e->m_Span;
                deref->m_Args.push_back(std::move(field));
                e->m_Args.insert(e->m_Args.begin(), std::move(deref));
                e->m_Text = std::string(k_Match.m_Rest);
                e->m_Kind = Expr::Kind::MethodCall;
                for (size_t i = 1; i < e->m_Args.size(); ++i)
                {
                    Expression(e->m_Args[i]);
                }
                return;
            }
            if (k_SingleSegment && !capture->m_ByCopy)
            {
                // `x.m(..)` -> `(*$env.x).m(..)`: the receiver is the captured place (a
                // reborrow), not a copy of the field's reference.
                e->m_Args.insert(e->m_Args.begin(), EnvRead(capture->m_Name, e->m_Span, *capture));
                e->m_Text = std::string(k_Match.m_Rest);
                e->m_Kind = Expr::Kind::MethodCall;
                for (size_t i = 1; i < e->m_Args.size(); ++i)
                {
                    Expression(e->m_Args[i]);
                }
                return;
            }
            if (!k_Match.m_Rest.empty())
            {
                e->m_Text = "$env." + capture->m_Name + "." + std::string(k_Match.m_Rest);
            }
            else
            {
                e->m_Args.insert(e->m_Args.begin(), EnvRead(capture->m_Name, e->m_Span, *capture));
                e->m_Text.clear();
                for (size_t i = 1; i < e->m_Args.size(); ++i)
                {
                    Expression(e->m_Args[i]);
                }
                return;
            }
        }
        for (auto& a : e->m_Args)
        {
            Expression(a, payload);
        }
        if (e->m_UpdateBase)
        {
            Expression(e->m_UpdateBase);
        }
        for (auto& arm : e->m_Arms)
        {
            Expression(arm->m_Guard);
            Expression(arm->m_Expr, returning);
            Statement(arm->m_Body);
        }
    }
    void Statement(S& st)
    {
        if (!st)
        {
            return;
        }
        const bool k_Returned = st->m_Kind == Stmt::Kind::Return ||
                                (m_Function.m_InferClosureResult && st == m_Function.m_Body->m_Statements.front());
        Expression(st->m_Expr, k_Returned
                                   ? (m_Function.m_InferClosureResult && m_Output ? m_Output : &m_Function.m_Result)
                                   : nullptr);
        Expression(st->m_Condition);
        Expression(st->m_Place);
        for (auto& child : st->m_Statements)
        {
            Statement(child);
        }
        Statement(st->m_Body);
        Statement(st->m_Otherwise);
        Statement(st->m_Init);
        Statement(st->m_Increment);
    }
    Function& m_Function;
    Structure& m_Env;
    const Type* m_Output;
    const ClosureFieldLookup& m_Lookup;
};
} // namespace
void RewriteClosure(Function& function, Structure& environment, const Type* output, const ClosureFieldLookup& lookup)
{
    ClosureRewriter(function, environment, output, lookup).Rewrite();
}

} // namespace Agni
