#include "sema/const_eval/Internal.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>

namespace Agni::ConstEval
{
namespace
{

using Internal::IsStdMetaBuiltin;
using Internal::Runnable;
using Internal::Scalar;

// The v1 subset check over a checked body: same constructs the Machine runs.
struct Subset
{
    const ConstEval::Resolve& m_Resolve;
    const Program* m_Program = nullptr;
    bool m_AllowTypeParam = false;
    std::optional<std::pair<Span, std::string>> m_Found = std::nullopt;
    // Parameter and `let` / `var` symbols seen so far (bindings precede their uses).
    std::unordered_set<int> m_Locals = {};
    void Refuse(Span at, std::string what)
    {
        if (!m_Found)
        {
            m_Found.emplace(at, std::move(what));
        }
    }
    void Expression(const Expr& e)
    {
        // Folded scalar constants (integer / bool `constant`, float `floating_constant`) run as
        // values, whatever their spelling (a const item read in the body).
        if (m_Found || e.m_Constant || e.m_FloatingConstant)
        {
            return;
        }
        switch (e.m_Kind)
        {
        case Expr::Kind::Integer:
        case Expr::Kind::Boolean:
        case Expr::Kind::Null:
        case Expr::Kind::OptionalTest:
        case Expr::Kind::Name:
            break;
        case Expr::Kind::Present:
            if (e.m_Args.size() != 1 || !e.m_Args[0] || !Runnable(e.m_Type, m_AllowTypeParam))
            {
                Refuse(e.m_Span, "this optional value");
                return;
            }
            break;
        case Expr::Kind::PlaceValue:
            if (e.m_Args.size() > 1)
            {
                Refuse(e.m_Span, "this expression");
                return;
            }
            break;
        case Expr::Kind::Float:
            break;
        case Expr::Kind::Unary:
        case Expr::Kind::Binary:
        case Expr::Kind::Cast:
            if (!Scalar(e.m_Type) || (!e.m_Args.empty() && e.m_Args[0] && !Scalar(e.m_Args[0]->m_Type)))
            {
                Refuse(e.m_Span, "a non-scalar operand (const fn v1 operators take integers, "
                                 "floats and bools)");
                return;
            }
            break;
        case Expr::Kind::Move:
        case Expr::Kind::Temporary:
            break;
        case Expr::Kind::Member:
            if (e.m_FieldIndices.empty() || e.m_Args.empty() || !e.m_Args[0] ||
                !Runnable(e.m_Args[0]->m_Type, m_AllowTypeParam))
            {
                Refuse(e.m_Span, "this field access");
                return;
            }
            break;
        case Expr::Kind::Index:
            if (e.m_Args.size() != 2 || !e.m_Args[0] || e.m_Args[0]->m_Type.m_Form != Type::Form::Array)
            {
                Refuse(e.m_Span, "an index of a non-array value");
                return;
            }
            break;
        case Expr::Kind::Call:
            if (IsStdMetaBuiltin(e, m_Program))
            {
                const std::string& method = e.m_InstanceCall->m_Generic->m_Name;
                if (method == "Field.name" || method == "Field.index" || method == "Field.offset" ||
                    method == "Field.annotation" || method == "Field.has" || method == "Field.is" ||
                    method == "Field.has_default" || method == "Field.default" || method == "Variant.name" ||
                    method == "Variant.tag" || method == "Variant.annotation" || method == "Variant.has" ||
                    method == "Method.name" || method == "Method.index" || method == "Method.arity" ||
                    method == "Method.has_receiver" || method == "Method.annotation" || method == "Method.has" ||
                    method == "Type.name" || method == "Type.annotation" || method == "Type.has")
                {
                    break;
                }
                Refuse(e.m_Span, "`meta::" + method + "` (borrows cannot run inside a `const fn`)");
                return;
            }
            if (!m_Resolve(e))
            {
                Refuse(e.m_Span, "a call to a function that is not a `const fn`");
                return;
            }
            break;
        case Expr::Kind::Initializer:
        case Expr::Kind::ArrayLiteral:
        case Expr::Kind::ArrayRepeat:
            if (!Runnable(e.m_Type, m_AllowTypeParam))
            {
                Refuse(e.m_Span, "a literal of a type const fn v1 cannot hold");
                return;
            }
            break;
        case Expr::Kind::PointerMethod:
            // L-7 slice 6: `memory::size_of<T>()` / `align_of<T>()` over a type parameter
            // (a concrete one folded above).
            if (e.m_Text == "distinct_repr" || e.m_Text == "enum_from_raw")
            {
                break; // Validate operand expressions below.
            }
            if (e.m_Text == "type_id" || e.m_Text == "meta_has_hidden" || e.m_Text == "meta_fn_annotation" ||
                e.m_Text == "meta_fn_has_annotation" ||
                (e.m_Text == "uninit_value" && Runnable(e.m_CastType.Get(), m_AllowTypeParam)))
            {
                return;
            }
            if (e.m_LayoutQuery && (e.m_Text == "size_of" || e.m_Text == "align_of"))
            {
                return;
            }
            Refuse(e.m_Span, e.m_LayoutQuery ? "a layout query over a type parameter (const fn v1 "
                                               "answers size_of / align_of per instance)"
                                             : "a pointer operation");
            return;
        case Expr::Kind::RawAddress:
        case Expr::Kind::Dereference:
            Refuse(e.m_Span, "a pointer operation");
            return;
        case Expr::Kind::New:
            Refuse(e.m_Span, "a heap allocation");
            return;
        case Expr::Kind::Variant: // RF2.d.6 (D1098): payload fields walk below
            if (!Runnable(e.m_Type, m_AllowTypeParam))
            {
                Refuse(e.m_Span, "this enum value");
                return;
            }
            break;
        case Expr::Kind::Match:
            if (e.m_Args.empty() || !e.m_Args[0] || !Runnable(e.m_Args[0]->m_Type, m_AllowTypeParam))
            {
                Refuse(e.m_Span, "a match over a value const fn v1 cannot hold (it matches enums "
                                 "and integers)");
                return;
            }
            for (const auto& arm : e.m_Arms)
            {
                if (arm->m_Wildcard && std::any_of(arm->m_Symbols.begin(), arm->m_Symbols.end(),
                                                   [](int symbol)
                                                   {
                                                       return symbol >= 0;
                                                   }))
                {
                    Refuse(arm->m_Span, "a binding of the whole match value");
                    return;
                }
                m_Locals.insert(arm->m_Symbols.begin(), arm->m_Symbols.end());
                if (arm->m_Guard)
                {
                    Expression(*arm->m_Guard);
                }
                if (arm->m_Body)
                { // D1107: an `if` arm's statements come before its value
                    Statement(*arm->m_Body);
                }
                if (arm->m_Expr)
                {
                    Expression(*arm->m_Expr);
                }
            }
            break;
        case Expr::Kind::Borrow:
        case Expr::Kind::MethodCall:
        case Expr::Kind::Try:
        case Expr::Kind::Await:
        case Expr::Kind::Length:
        case Expr::Kind::Subslice:
            Refuse(e.m_Span, "this expression");
            return;
        }
        if (e.m_Kind == Expr::Kind::Name && !Runnable(e.m_Type, m_AllowTypeParam))
        {
            Refuse(e.m_Span, "a value of a type const fn v1 cannot hold (it runs integers, floats, "
                             "bools and structs / arrays of them)");
            return;
        }
        // Folded constants returned above; any other name must be a parameter or local
        // (the Machine reads only those), not a `static` / global.
        if (e.m_Kind == Expr::Kind::Name && !m_Locals.contains(e.m_Symbol) && !e.m_BoundInterface)
        {
            Refuse(e.m_Span, "a read of non-constant '" + e.m_Text + "'");
            return;
        }
        for (const auto& arg : e.m_Args)
        {
            if (arg)
            {
                Expression(*arg);
            }
        }
        if (e.m_UpdateBase)
        {
            Expression(*e.m_UpdateBase);
        }
    }
    void Statement(const Stmt& st)
    {
        if (m_Found)
        {
            return;
        }
        switch (st.m_Kind)
        {
        case Stmt::Kind::Block:
            if (st.m_UnsafeBlock)
            {
                Refuse(st.m_Span, "an `unsafe` block");
                return;
            }
            break;
        case Stmt::Kind::Binding:
            m_Locals.insert(st.m_Symbol);
            break;
        case Stmt::Kind::IfLet:
            if (!Runnable(st.m_Type, m_AllowTypeParam) || !st.m_Condition || st.m_Condition->m_Type.Reference())
            {
                Refuse(st.m_Span, "a borrowed or non-constant `if let`");
                return;
            }
            m_Locals.insert(st.m_Symbol);
            break;
        case Stmt::Kind::ConstFor:
            m_Locals.insert(st.m_Symbol);
            if (st.m_Body)
            {
                Statement(*st.m_Body);
            }
            return;
        case Stmt::Kind::Expression:
        case Stmt::Kind::If:
        case Stmt::Kind::While:
        case Stmt::Kind::Return:
        case Stmt::Kind::Match: // RF2.d.6: its Expr::Kind::Match walks the arms
            break;
        case Stmt::Kind::Assign:
        {
            // A local or a field / element chain rooted at one (slice 4b).
            const Expr* root = st.m_Place.Get();
            while (root && (root->m_Kind == Expr::Kind::Member || root->m_Kind == Expr::Kind::Index) &&
                   !root->m_Args.empty())
            {
                root = root->m_Args[0].Get();
            }
            if (!root || root->m_Kind != Expr::Kind::Name)
            {
                Refuse(st.m_Span, "an assignment through a non-local place (const fn v1 writes "
                                  "locals and their fields / elements)");
                return;
            }
            break;
        }
        case Stmt::Kind::Break:
        case Stmt::Kind::Continue:
            if (!st.m_Label.Empty())
            {
                Refuse(st.m_Span, "a labeled `break` / `continue`");
                return;
            }
            break;
        case Stmt::Kind::Defer:
            Refuse(st.m_Span, "a `defer`");
            return;
        case Stmt::Kind::For:
        case Stmt::Kind::Discard:
            Refuse(st.m_Span, "this statement");
            return;
        }
        for (const E* e : {&st.m_Expr, &st.m_Condition, &st.m_Place})
        {
            if (*e)
            {
                Expression(**e);
            }
        }
        for (const auto& child : st.m_Statements)
        {
            Statement(*child);
        }
        for (const S* child : {&st.m_Body, &st.m_Otherwise, &st.m_Init, &st.m_Increment})
        {
            if (*child)
            {
                Statement(**child);
            }
        }
    }
};

} // namespace

auto RefusedConstruct(const Function& f, const Resolve& resolve, const Program* program)
    -> std::optional<std::pair<Span, std::string>>
{
    const bool k_AllowOwnerParam = f.m_OwnerGenerics > 0;
    Subset subset{resolve, program, k_AllowOwnerParam};
    if (!Runnable(f.m_Result, k_AllowOwnerParam))
    {
        subset.Refuse(f.m_Span, "a result type const fn v1 cannot hold (it returns integers, "
                                "floats, bools and structs / arrays of them)");
    }
    for (const auto& p : f.m_Parameters)
    {
        if (!Runnable(p.m_Type, k_AllowOwnerParam))
        {
            subset.Refuse(f.m_Span, "a parameter type const fn v1 cannot hold (it takes integers, "
                                    "floats, bools and structs / arrays of them)");
        }
        subset.m_Locals.insert(p.m_Symbol);
    }
    if (f.m_Body)
    {
        subset.Statement(*f.m_Body);
    }
    return subset.m_Found;
}

} // namespace Agni::ConstEval
