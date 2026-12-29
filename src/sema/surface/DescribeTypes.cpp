#include "sema/surface/DescribeInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Projection.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"
#include "support/Fingerprint.hpp"

namespace Agni
{

void AppendGenericNames(std::string& out, const std::vector<GenericParam>& generics)
{
    if (generics.empty())
    {
        return;
    }
    for (size_t gi = 0; gi < generics.size(); ++gi)
    {
        const auto& g = generics[gi];
        // DF.3a: the `linear` / `ref` prefixes change which instances exist
        // (agni-deep-9).
        out.push_back(gi == 0 ? '<' : ',');
        if (g.m_Linear)
        {
            out += "linear ";
        }
        if (g.m_Ref)
        {
            out += "ref ";
        }
        if (g.m_ConstType)
        {
            out += "const ";
        }
        out += g.m_Name;
        // D-P2.20 audit: everything an importer's check of `S<X>` / `f<X>` / `I<X>`
        // reads: a const param's type, the bounds (with written interface args and
        // `Fn(A): R` signatures) and an interface param's default.
        if (g.m_ConstType)
        {
            out.push_back(':');
            out += g.m_ConstType->m_Name.Str();
        }
        for (size_t i = 0; i < g.m_Bounds.size(); ++i)
        {
            out.push_back(i ? '+' : ':');
            out += g.m_Bounds[i];
            if (i < g.m_BoundArgs.size() && g.m_BoundArgs[i])
            {
                out.push_back('[');
                for (const auto& a : *g.m_BoundArgs[i])
                {
                    out += a.m_Type.m_Name.Str();
                    out.push_back(';');
                }
                out.push_back(']');
            }
        }
        if (g.m_FnBound)
        {
            out += " fn";
            if (g.m_FnBoundMutable)
            {
                out += "mut";
            }
            if (g.m_FnBoundOnce)
            {
                out += "once";
            }
            if (g.m_FnBoundLending)
            {
                out += "+lending";
            }
            out.push_back('=');
            out += g.m_FnBound->m_Name.Str();
        }
        if (g.m_DefaultType)
        {
            out.push_back('=');
            out += g.m_DefaultType->m_Name.Str();
        }
    }
    out.push_back('>');
}

// R4c c5: a template's parameter list (its instances' layouts depend on the
// order).
auto GenericNames(const std::vector<GenericParam>& generics) -> std::string
{
    std::string text;
    AppendGenericNames(text, generics);
    return text;
}

// The folded value of constant `c` as interface text, `type=value`. A static
// view literal hashes its bytes (RF1.c), a float prints its bits, an integer
// prints decimal. PF1.c: a checked composite constant tree as text: node kind,
// type, folded leaves (integers as four 64-bit words, floats as bits), children
// in order.
void CompositeConstantText(const Expr& e, std::string& out)
{
    if (e.m_Kind == Expr::Kind::Integer && e.m_Literal == Expr::Literal::Text)
    {
        out += "(text ";
        AppendSurfaceInt(out, e.m_Text.size());
        out.push_back(':');
        out += e.m_Text;
        out.push_back(')');
        return;
    }
    out.push_back('(');
    AppendSurfaceInt(out, static_cast<int>(e.m_Kind));
    out.push_back(' ');
    out += DisplayType(e.m_Type);
    out.push_back(' ');
    out += e.m_Text;
    if (!e.m_LinkName.Empty())
    {
        out += " @";
        out += e.m_LinkName.Str();
    }
    if (e.m_Constant)
    {
        const Wide k_Value = *e.m_Constant;
        using Bits = unsigned _BitInt(256);
        const auto k_Bits = static_cast<Bits>(k_Value);
        for (unsigned word = 0; word < 4U; ++word)
        {
            out.push_back(' ');
            AppendSurfaceInt(out, static_cast<uint64_t>(k_Bits >> (64U * word)));
        }
    }
    else if (e.m_FloatingConstant)
    {
        out += " f";
        out += FloatingBits(*e.m_FloatingConstant);
    }
    if (e.m_Kind == Expr::Kind::Variant)
    {
        out += " v"; // RF2.d.1 (F-034): the tag; an importer copies it
        AppendSurfaceInt(out, e.m_Symbol);
    }
    for (const auto k_Index : e.m_FieldIndices)
    {
        out += " #";
        AppendSurfaceInt(out, k_Index);
    }
    for (const auto& arg : e.m_Args)
    {
        if (arg)
        {
            CompositeConstantText(*arg, out);
        }
    }
    if (e.m_UpdateBase)
    {
        out += " ..";
        CompositeConstantText(*e.m_UpdateBase, out);
    }
    if (e.m_Count && e.m_Count->m_Constant)
    {
        out += " x";
        AppendSurfaceInt(out, static_cast<uint64_t>(*e.m_Count->m_Constant));
    }
    out.push_back(')');
}

void AppendConstantValueText(std::string& out, const Constant& c)
{
    if (StaticViewLiteral(c))
    { // RF1.c: the bytes enter the hash, not the text
        if (c.m_Expr->m_Literal == Expr::Literal::DirEntries)
        {
            out += DisplayType(c.m_Type);
            out += "=dir";
            AppendSurfaceInt(out, c.m_Expr->m_Args.size());
            for (const auto& arg : c.m_Expr->m_Args)
            {
                const auto [k_Low, k_High] = FnvPair(arg->m_Text);
                out.push_back(':');
                AppendSurfaceInt(out, arg->m_Text.size());
                out.push_back(':');
                AppendSurfaceInt(out, k_Low);
                out.push_back(':');
                AppendSurfaceInt(out, k_High);
            }
            return;
        }
        const auto [k_Low, k_High] = FnvPair(c.m_Expr->m_Text);
        out += DisplayType(c.m_Type);
        out += "=view";
        AppendSurfaceInt(out, static_cast<int>(c.m_Expr->m_Literal));
        out.push_back(':');
        AppendSurfaceInt(out, c.m_Expr->m_Text.size());
        out.push_back(':');
        AppendSurfaceInt(out, k_Low);
        out.push_back(':');
        AppendSurfaceInt(out, k_High);
        return;
    }
    if (c.m_Expr->m_FloatingConstant)
    {
        out += c.m_Type.m_Name.Str();
        out.push_back('=');
        out += FloatingBits(*c.m_Expr->m_FloatingConstant);
        return;
    }
    if (CompositeConstant(c))
    { // PF1.c: importers copy the tree, so all of it is interface
        out += DisplayType(c.m_Type);
        out.push_back('=');
        CompositeConstantText(*c.m_Expr, out);
        return;
    }
    if (!c.m_Expr->m_Constant)
    {
        out += c.m_Type.m_Name.Str();
        out += "=unfolded";
        return;
    }
    Wide value = *c.m_Expr->m_Constant;
    const bool k_Negative = value < 0;
    if (k_Negative)
    {
        value = -value;
    }
    char digits[96];
    size_t len = 0;
    do
    {
        digits[len++] = static_cast<char>('0' + static_cast<int>(value % 10));
        value /= 10;
    } while (value);
    if (k_Negative)
    {
        digits[len++] = '-';
    }
    out += c.m_Type.m_Name.Str();
    out.push_back('=');
    for (size_t i = len; i > 0; --i)
    {
        out.push_back(digits[i - 1]);
    }
}

void ConstFnSpeller::Symbol(int s)
{
    if (s >= 0)
    {
        m_Out += " $";
        AppendSurfaceInt(m_Out, m_Locals.try_emplace(s, static_cast<int>(m_Locals.size())).first->second);
    }
}

void ConstFnSpeller::SpellExpr(const Expr& e)
{
    m_Out.push_back('(');
    AppendSurfaceInt(m_Out, static_cast<int>(e.m_Kind));
    m_Out.push_back(' ');
    m_Out += e.m_Text;
    m_Out.push_back(' ');
    m_Out += DisplayType(e.m_Type);
    if (e.m_Constant)
    {
        const Wide k_Value = *e.m_Constant;
        using Bits = unsigned _BitInt(256);
        const auto k_Bits = static_cast<Bits>(k_Value);
        for (unsigned word = 0; word < 4U; ++word)
        {
            m_Out.push_back(' ');
            AppendSurfaceInt(m_Out, static_cast<uint64_t>(k_Bits >> (64U * word)));
        }
    }
    else if (e.m_FloatingConstant)
    {
        m_Out += " f";
        m_Out += FloatingBits(*e.m_FloatingConstant);
    }
    else
    {
        if (e.m_Kind == Expr::Kind::Cast)
        {
            m_Out += " as ";
            m_Out += DisplayType(e.m_CastType);
        }
        if (!e.m_LinkName.Empty())
        {
            m_Out += " @";
            m_Out += e.m_LinkName;
        }
        if (e.m_Kind == Expr::Kind::Name)
        {
            Symbol(e.m_Symbol);
        }
        for (const auto k_Index : e.m_FieldIndices)
        {
            m_Out += " #";
            AppendSurfaceInt(m_Out, k_Index);
        }
        for (const auto& arg : e.m_Args)
        {
            if (arg)
            {
                SpellExpr(*arg);
            }
        }
        if (e.m_InstanceCall && e.m_InstanceCall->m_Generic)
        {
            m_Out += " $inst ";
            m_Out += e.m_InstanceCall->m_Generic->m_LinkName;
            for (const auto& a : e.m_InstanceCall->m_Args)
            {
                m_Out.push_back('<');
                m_Out += DisplayType(a);
            }
        }
        for (const auto& arm : e.m_Arms)
        {
            if (arm)
            {
                m_Out += " arm:";
                m_Out += arm->m_Variant;
                if (arm->m_Guard)
                {
                    SpellExpr(*arm->m_Guard);
                }
                if (arm->m_Expr)
                {
                    SpellExpr(*arm->m_Expr);
                }
                if (arm->m_Body)
                {
                    SpellStmt(*arm->m_Body);
                }
            }
        }
    }
    m_Out.push_back(')');
}

void ConstFnSpeller::SpellStmt(const Stmt& st)
{
    m_Out.push_back('{');
    AppendSurfaceInt(m_Out, static_cast<int>(st.m_Kind));
    m_Out.push_back(' ');
    m_Out += st.m_Label;
    if (st.m_Kind == Stmt::Kind::Binding)
    {
        Symbol(st.m_Symbol);
    }
    for (const auto* e : {&st.m_Expr, &st.m_Condition, &st.m_Place})
    {
        if (*e)
        {
            SpellExpr(**e);
        }
        else
        {
            m_Out += " -";
        }
    }
    for (const auto& child : st.m_Statements)
    {
        SpellStmt(*child);
    }
    for (const auto* child : {&st.m_Body, &st.m_Otherwise, &st.m_Init, &st.m_Increment})
    {
        if (*child)
        {
            SpellStmt(**child);
        }
        else
        {
            m_Out += " -";
        }
    }
    m_Out.push_back('}');
}

namespace
{
// D787: the whitelist of inline_projection: reads of parameters, fields, view
// lengths / data pointers, pointer casts and StringView bytes. None calls,
// allocates, checks or panics, so the value is the same wherever it is computed
// and lowering needs no source position for it.
auto ProjectionExpr(const Function& f, const Expr& e) -> bool
{
    if (e.m_Constant || e.m_FloatingConstant)
    {
        return false;
    }
    const auto k_Operand = [&](size_t count)
    {
        return e.m_Args.size() == count && e.m_Args[0] && ProjectionExpr(f, *e.m_Args[0]);
    };
    switch (e.m_Kind)
    {
    case Expr::Kind::Name:
        return e.m_LinkName.Empty() && e.m_DynSlot == -1 && e.m_Args.empty() &&
               std::ranges::any_of(f.m_Parameters,
                                   [&](const Parameter& p)
                                   {
                                       return p.m_Symbol == e.m_Symbol;
                                   });
    case Expr::Kind::Member:
        return !e.m_FieldIndices.empty() && k_Operand(1);
    case Expr::Kind::Dereference:
        return e.m_Args.size() == 1 && e.m_Args[0] && !e.m_Args[0]->m_Type.Pointer() && k_Operand(1);
    case Expr::Kind::Length:
        return k_Operand(1);
    case Expr::Kind::PointerMethod:
        return (e.m_Text == "as_ptr" || e.m_Text == "cast" || e.m_Text == "cast_const") && k_Operand(1);
    case Expr::Kind::Cast:
        return e.m_Args.size() == 1 && e.m_Args[0] && e.m_Args[0]->m_Type.StringView() && k_Operand(1);
    case Expr::Kind::Integer:
    case Expr::Kind::Float:
    case Expr::Kind::Boolean:
    case Expr::Kind::Call:
    case Expr::Kind::Unary:
    case Expr::Kind::Binary:
    case Expr::Kind::Initializer:
    case Expr::Kind::Null:
    case Expr::Kind::Present:
    case Expr::Kind::OptionalTest:
    case Expr::Kind::Borrow:
    case Expr::Kind::Move:
    case Expr::Kind::MethodCall:
    case Expr::Kind::Temporary:
    case Expr::Kind::PlaceValue:
    case Expr::Kind::New:
    case Expr::Kind::Variant:
    case Expr::Kind::Match:
    case Expr::Kind::Try:
    case Expr::Kind::Await:
    case Expr::Kind::ArrayLiteral:
    case Expr::Kind::ArrayRepeat:
    case Expr::Kind::Index:
    case Expr::Kind::Subslice:
    case Expr::Kind::RawAddress:
        return false;
    }
    return false;
}

void ProjectionSpell(const Function& f, const Expr& e, std::string& out)
{
    out += std::to_string(static_cast<int>(e.m_Kind));
    out += ':';
    // A parameter read spells its index (below), not its name: renaming a
    // parameter is not an interface change and must not rekey importers.
    if (e.m_Kind != Expr::Kind::Name)
    {
        out += e.m_Text;
    }
    out += ':';
    out += e.m_Type.m_Name.Str();
    for (const size_t k_Index : e.m_FieldIndices)
    {
        out += '.';
        out += std::to_string(k_Index);
    }
    if (e.m_Kind == Expr::Kind::Name)
    {
        for (size_t i = 0; i < f.m_Parameters.size(); ++i)
        {
            if (f.m_Parameters[i].m_Symbol == e.m_Symbol)
            {
                out += "#" + std::to_string(i);
            }
        }
    }
    out += '(';
    for (const auto& arg : e.m_Args)
    {
        ProjectionSpell(f, *arg, out);
        out += ',';
    }
    out += ')';
}
} // namespace

auto InlineProjection(const Function& f) -> const Expr*
{
    if (f.m_Test || f.m_Bench || f.m_Builtin || f.m_Placeholder || f.m_Poisoned || f.m_PartialBody || f.m_Closure ||
        f.m_Instance || f.m_NeverResult || f.m_UnsafeFunction || f.m_CAbi != Function::CAbi::None ||
        !f.m_Generics.empty() || f.m_OwnerGenerics != 0 || f.m_InlineHint == "noinline" || !f.m_Body ||
        f.m_Body->m_Kind != Stmt::Kind::Block || f.m_Body->m_Statements.size() != 1 || f.m_Result.NeedsCleanup() ||
        f.m_Result.m_Name == "void")
    {
        return nullptr;
    }
    const auto& only = *f.m_Body->m_Statements[0];
    if (only.m_Kind != Stmt::Kind::Return || !only.m_Expr)
    {
        return nullptr;
    }
    for (const auto& p : f.m_Parameters)
    {
        if (p.m_Symbol < 0 || p.m_RawAddress || p.m_Params || p.m_Type.NeedsCleanup())
        {
            return nullptr;
        }
    }
    return ProjectionExpr(f, *only.m_Expr) ? only.m_Expr.Get() : nullptr;
}

auto ProjectionText(const Function& f, const Expr& body) -> std::string
{
    std::string text;
    ProjectionSpell(f, body, text);
    return text;
}

} // namespace Agni
