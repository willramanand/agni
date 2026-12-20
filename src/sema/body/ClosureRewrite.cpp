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
    [[nodiscard]]
    auto FindCapture(std::string_view text) const -> Function::Capture*
    {
        const auto k_Root = text.substr(0, text.find('.'));
        auto& captures = m_Function.m_ClosureCaptures;
        const auto k_Found = std::ranges::find(captures, k_Root, &Function::Capture::m_Name);
        return k_Found == captures.end() ? nullptr : &*k_Found;
    }

    // The environment parameter must be by value before we check a body that
    // returns an owned capture. Only a noncopyable projection consumes it. A
    // closure returning x.id from an owned x can still be called repeatedly when
    // id is Copy.

    void ReturnedCapture(const Expr& value, Function::Capture* capture)
    {
        const Expr* root = &value;
        std::vector<std::string> suffix;
        while (root->m_Kind == Expr::Kind::Member)
        {
            suffix.push_back(root->m_Text);
            root = root->m_Args[0].Get();
        }
        if (root->m_Kind != Expr::Kind::Name)
        {
            return;
        }
        // Before expand_name, x.a is usually a dotted Name, (x).a a Member.
        auto dot = root->m_Text.find('.');

        if (root != &value)
        {
            capture = FindCapture(root->m_Text);
        }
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
        const auto k_Project = [&](const std::string& name)
        {
            if (type->Reference() || type->m_Form == Type::Form::Owner)
            {
                return false;
            }

            type = m_Lookup(*type, name, value.m_Span);
            return type != nullptr;
        };
        while (dot != std::string::npos)
        {
            const auto k_Begin = dot + 1;
            dot = root->m_Text.find('.', k_Begin);
            if (!k_Project(root->m_Text.substr(k_Begin, dot - k_Begin)))
            {
                return;
            }
        }
        for (auto it = suffix.rbegin(); it != suffix.rend(); ++it)
        {
            if (!k_Project(*it))
            {
                return;
            }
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
    void Expression(E& e, const Type* returning = nullptr)
    {
        if (!e)
        {
            return;
        }

        const Type* payload = nullptr;
        auto* capture = (e->m_Kind == Expr::Kind::Name || (e->m_Kind == Expr::Kind::Call && !e->m_Text.empty()))
                            ? FindCapture(e->m_Text)
                            : nullptr;
        if (returning && !m_Env.m_ClosureOnce)
        {
            ReturnedCapture(*e, capture);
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
                if (!a || a->m_Kind != Expr::Kind::Name || a->m_Text.find('.') != std::string::npos)
                {
                    continue;
                }
                if (const auto* argument = FindCapture(a->m_Text); argument && argument->m_Reborrow == 2)
                {
                    auto place = MakeExpr();
                    place->m_Kind = Expr::Kind::Dereference;
                    place->m_Text = "*";
                    place->m_Span = a->m_Span;
                    place->m_Args.push_back(EnvRead(a->m_Text, a->m_Span, *argument));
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
            if (e->m_Text.find('.') != std::string::npos)
            {
                e->m_Text = "$env." + e->m_Text;
            }
            else
            {
                e = EnvRead(e->m_Text, e->m_Span, *capture);
                return;
            }
        }
        else if (e->m_Kind == Expr::Kind::Call && !e->m_Text.empty() && capture)
        {
            const auto k_Dot = e->m_Text.find('.');
            if (k_Dot != std::string::npos && e->m_Text.find('.', k_Dot + 1) == std::string::npos &&
                capture->m_Reborrow == 2)
            {
                // d3 slice 4: `x.m(..)` on an exclusive `&mut T` capture ->
                // `(*$env.x).m(..)` (the field's `&mut` reborrows; copying it out would
                // move it).
                auto field = MakeExpr();
                field->m_Kind = Expr::Kind::Name;
                field->m_Text = "$env." + e->m_Text.substr(0, k_Dot);
                field->m_Span = e->m_Span;
                auto deref = MakeExpr();
                deref->m_Kind = Expr::Kind::Dereference;
                deref->m_Text = "*";
                deref->m_Span = e->m_Span;
                deref->m_Args.push_back(std::move(field));
                e->m_Args.insert(e->m_Args.begin(), std::move(deref));
                e->m_Text = e->m_Text.substr(k_Dot + 1);
                e->m_Kind = Expr::Kind::MethodCall;
                for (size_t i = 1; i < e->m_Args.size(); ++i)
                {
                    Expression(e->m_Args[i]);
                }
                return;
            }
            if (k_Dot != std::string::npos && e->m_Text.find('.', k_Dot + 1) == std::string::npos && !capture->m_ByCopy)
            {
                // `x.m(..)` -> `(*$env.x).m(..)`: the receiver is the captured place (a
                // reborrow), not a copy of the field's reference.
                e->m_Args.insert(e->m_Args.begin(), EnvRead(e->m_Text.substr(0, k_Dot), e->m_Span, *capture));
                e->m_Text = e->m_Text.substr(k_Dot + 1);
                e->m_Kind = Expr::Kind::MethodCall;
                for (size_t i = 1; i < e->m_Args.size(); ++i)
                {
                    Expression(e->m_Args[i]);
                }
                return;
            }
            if (k_Dot != std::string::npos)
            {
                e->m_Text = "$env." + e->m_Text;
            }
            else
            {
                e->m_Args.insert(e->m_Args.begin(), EnvRead(e->m_Text, e->m_Span, *capture));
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
