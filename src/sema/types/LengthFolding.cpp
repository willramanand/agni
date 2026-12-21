#include "sema/types/LengthFolding.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ConstEval.hpp"
#include "DiagnosticRules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "ir/Builder.hpp"
#include "ir/CheckedShape.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/generics/ConstEvaluation.hpp"
#include "sema/generics/ParameterLookup.hpp"
#include "sema/LookupDiagnostics.hpp"
#include "sema/MemberLookup.hpp"
#include "sema/passes/Deprecation.hpp"
#include "sema/Substitution.hpp"
#include "sema/types/LayoutQueries.hpp"
#include "sema/types/Resolve.hpp"
#include "sema/Visibility.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Annotations.hpp"

namespace Agni
{

namespace
{
// Folds an array length: integer literals, integer const items, layout queries
// (D671) and
// + - * / with parentheses. Every operand and intermediate stays in [0, 2^64);
// recursion is bounded by the parser's expression depth limit. Set when a fold
// reached a template's own const parameter (placeholder 1): arithmetic over it
// is checked per instance, not on the template (`u8[N - 2]` is valid for N >=
// 2).
auto FoldPlaceholder() -> bool&
{
    thread_local bool foldPlaceholder = false;
    return foldPlaceholder;
}
// L-7 slice 3: the ready const fn (checked body, v1 subset) `name` spells from
// `unit`.
auto ReadyConstFn(Program& program, Unit& unit, const std::string& name) -> const Function*
{
    const Module* owner = &unit.m_Module;
    std::string member = name;
    if (const auto k_Selected = FindModuleMember(program, unit, name))
    {
        owner = k_Selected->first;
        member = k_Selected->second;
    }
    for (const auto& f : owner->m_Functions)
    {
        if (f.m_Name == member && f.m_ConstFn && f.m_ConstReady)
        {
            return &f;
        }
    }
    return nullptr;
}
auto MakeLengthInt(Wide value, Span span) -> E
{
    auto out = MakeExpr();
    out->m_Kind = Expr::Kind::Integer;
    out->m_Span = span;
    out->m_Text = ConstArgumentText(value);
    out->m_Constant = value;
    return out;
}
auto MakeLengthName(std::string name, Span span) -> E
{
    auto out = MakeExpr();
    out->m_Kind = Expr::Kind::Name;
    out->m_Span = span;
    out->m_Text = std::move(name);
    return out;
}
auto MakeLengthUnary(std::string op, E inner, Span span) -> E
{
    auto out = MakeExpr();
    out->m_Kind = Expr::Kind::Unary;
    out->m_Span = span;
    out->m_Text = std::move(op);
    out->m_Args.push_back(std::move(inner));
    return out;
}
auto MakeLengthBinary(std::string op, E lhs, E rhs, Span span) -> E
{
    auto out = MakeExpr();
    out->m_Kind = Expr::Kind::Binary;
    out->m_Span = span;
    out->m_Text = std::move(op);
    out->m_Args.push_back(std::move(lhs));
    out->m_Args.push_back(std::move(rhs));
    return out;
}
template <typename FailFn>
auto EvalLengthBinary(Wide a, Wide b, std::string_view op, const FailFn& invalid) -> Wide
{
    using Bits = unsigned _BitInt(256);
    const Wide k_Limit = static_cast<Wide>((Bits{1} << 64U) - 1);
    if (op == "+")
    {
        if (a + b > k_Limit)
        {
            invalid("overflow");
            return 0;
        }
        return a + b;
    }
    if (op == "-")
    {
        if (a < b)
        {
            invalid("negative result");
            return 0;
        }
        return a - b;
    }
    if (op == "*")
    {
        if (b != 0 && a > k_Limit / b)
        {
            invalid("overflow");
            return 0;
        }
        return a * b;
    }
    if (b == 0)
    {
        invalid("division by zero");
        return 0;
    }
    return a / b;
}
auto SubstituteLengthNode(const Expr& e, const std::function<const Type*(std::string_view)>& lookup, Source* source)
    -> LengthFold
{
    const auto k_Invalid = [&](const std::string& what) -> void
    {
        const std::string k_Msg = "invalid array length arithmetic: " + what;
        if (source)
        {
            RecordThreadStop(*source, "E0501", k_Msg, e.m_Span);
            return;
        }
        std::fprintf(stderr, "internal error: %s\n", k_Msg.c_str());
        std::fflush(stderr);
        std::abort();
    };
    switch (e.m_Kind)
    {
    case Expr::Kind::Integer:
        return {*e.m_Constant, nullptr};
    case Expr::Kind::Name:
        if (const Type* bound = lookup(e.m_Text))
        {
            if (IsConstArgument(*bound))
            {
                const Wide k_Value = ConstArgumentValue(*bound);
                if (k_Value < 0)
                {
                    k_Invalid("const parameter '" + e.m_Text + "' is negative");
                    return {};
                }
                return {k_Value, nullptr};
            }
            if (bound->m_Form == Type::Form::Parameter)
            {
                return {1, MakeLengthName(bound->m_Name.Str(), e.m_Span)};
            }
        }
        return {1, MakeLengthName(e.m_Text, e.m_Span)};
    case Expr::Kind::Unary:
    {
        LengthFold inner = SubstituteLengthNode(*e.m_Args[0], lookup, source);
        if (HasThreadBail())
        {
            return {};
        }
        if (inner.m_Expr)
        {
            return {0, MakeLengthUnary(e.m_Text, std::move(inner.m_Expr), e.m_Span)};
        }
        if (inner.m_Value != 0)
        {
            k_Invalid("negative result");
            return {};
        }
        return {0, nullptr};
    }
    case Expr::Kind::Binary:
    {
        LengthFold a = SubstituteLengthNode(*e.m_Args[0], lookup, source);
        if (HasThreadBail())
        {
            return {};
        }
        LengthFold b = SubstituteLengthNode(*e.m_Args[1], lookup, source);
        if (HasThreadBail())
        {
            return {};
        }
        if (a.m_Expr || b.m_Expr)
        {
            auto lhs = a.m_Expr ? std::move(a.m_Expr) : MakeLengthInt(a.m_Value, e.m_Args[0]->m_Span);
            auto rhs = b.m_Expr ? std::move(b.m_Expr) : MakeLengthInt(b.m_Value, e.m_Args[1]->m_Span);
            return {1, MakeLengthBinary(e.m_Text, std::move(lhs), std::move(rhs), e.m_Span)};
        }
        return {EvalLengthBinary(a.m_Value, b.m_Value, e.m_Text, k_Invalid), nullptr};
    }
    case Expr::Kind::Float:
    case Expr::Kind::Boolean:
    case Expr::Kind::Call:
    case Expr::Kind::Cast:
    case Expr::Kind::Initializer:
    case Expr::Kind::Member:
    case Expr::Kind::Null:
    case Expr::Kind::Present:
    case Expr::Kind::OptionalTest:
    case Expr::Kind::Borrow:
    case Expr::Kind::Dereference:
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
    case Expr::Kind::Length:
    case Expr::Kind::Subslice:
    case Expr::Kind::RawAddress:
    case Expr::Kind::PointerMethod:
        return {1, MakeLengthName(e.m_Text, e.m_Span)};
    }
    return {1, MakeLengthName(e.m_Text, e.m_Span)};
}

} // namespace
PlaceholderScope::PlaceholderScope() : m_Saved(std::exchange(FoldPlaceholder(), false))
{
}
PlaceholderScope::~PlaceholderScope()
{
    FoldPlaceholder() = m_Saved;
}
// c5 slice 7 (D484): a const argument of a generic type's instance (`Buf<u8,
// 4>`) is kept in the instance's args as a Named type spelled by its decimal
// value (no type name starts with a digit or '-'), so names, link names and
// lookups treat it like any other argument. The const parameter `name` in scope
// (a generic type's own fields or an instance's), if any.
auto ConstParameter(const Program& program, std::string_view name) -> const GenericParam*
{
    const auto* params = ActiveTypeParameters(program);
    if (!params)
    {
        return nullptr;
    }
    for (const auto& p : *params)
    {
        if (p.m_ConstType && p.m_Name == name)
        {
            return &p;
        }
    }
    return nullptr;
}
auto FindCheckedIntConstant(Program& program, Unit& unit, const std::string& name, Span span, const LocalNames* locals,
                            const char* context, bool requireFound) -> std::optional<Wide>
{
    Source* sourcePtr = ActiveUnitSource(unit);
    if (!sourcePtr)
    {
        return std::nullopt;
    }
    auto& source = *sourcePtr;
    const auto k_Root = name.substr(0, name.find('.'));
    if (locals && (*locals)(k_Root))
    {
        if (!requireFound)
        {
            return std::nullopt;
        }
        RecordThreadStop(source, "E0102",
                         std::string(context) + " name const items; '" + k_Root + "' is a local binding", span);
        return std::nullopt;
    }
    if (name.find('.') != std::string::npos)
    {
        bool parameter = false;
        EachNamedParameter(ActiveTypeParameters(program), k_Root,
                           [&](const GenericParam& p)
                           {
                               parameter = parameter || !p.m_ConstType;
                           });
        if (parameter)
        {
            if (!requireFound)
            {
                return std::nullopt;
            }
            RecordThreadStop(source, "E0901",
                             "an associated constant '" + name +
                                 "' as an array length in a generic body is not supported yet "
                                 "(lengths fold before instances); use a concrete type's "
                                 "constant, or a slice",
                             span);
            return std::nullopt;
        }
    }
    const Module* target = &unit.m_Module;
    std::string member = name;
    if (auto selected = FindModuleMember(program, unit, name))
    {
        target = selected->first;
        member = selected->second;
    }
    else if (name.find('.') != std::string::npos)
    {
        if (!LookupConstantOrAbort(unit.m_Module, name))
        {
            if (!requireFound)
            {
                return std::nullopt;
            }
            RecordThreadStop(source, "E0110",
                             std::string("unknown module qualification in ") + context + " '" + name + "'", span);
            return std::nullopt;
        }
        // R4-11: a concrete conformance's `const S.N` is a module constant named
        // "S.N".
    }
    if (const Constant* found = LookupConstantOrAbort(*target, member))
    {
        const Constant& constant = *found;
        if (target != &unit.m_Module && !constant.m_PublicSymbol)
        {
            RecordThreadStop(source,
                             DiagnosticRules::WithSubject(
                                 source, "E0111", "constant '" + name + "' is private to module " + target->m_Name,
                                 span, PrivateDeclaration{target->m_Name, constant.m_Name, constant.m_Span}));
            return std::nullopt;
        }
        RequireVisibleMember(program, unit, *target, member, name, span);
        if (HasThreadBail())
        {
            return std::nullopt;
        }
        if (constant.m_Poisoned)
        {
            RecordThreadPoisoned();
            return std::nullopt;
        }
        if (!constant.m_Expr->m_Constant)
        {
            RecordThreadStop(source, "E0102",
                             std::string(context) + " constant '" + name +
                                 "' must be declared before use with an integer value",
                             span);
            return std::nullopt;
        }
        if (!constant.m_Type.Integer())
        {
            RecordThreadStop(source, "E0102",
                             std::string(context) + " constant '" + name + "' must have an integer type", span);
            return std::nullopt;
        }
        for (const auto& u : program.m_Units)
        {
            if (&u->m_Module == target && u->m_Source)
            {
                Annotations::DeprecationInfo info;
                if (Annotations::ParseLeadingDeprecation(u->m_Source->m_Text, constant.m_Span.m_Start,
                                                         constant.m_Span.m_End, info))
                {
                    EmitDeprecationWarning(program, unit, source, span, constant.m_Name, info, &constant);
                }
                break;
            }
        }
        return *constant.m_Expr->m_Constant;
    }
    if (requireFound)
    {
        RecordThreadStop(source, MissingName(source, DiagnosticRules::k_UnknownConstant, name, span,
                                             "unknown constant '" + name + "' in " + context, "resolve-constant"));
    }
    return std::nullopt;
}
auto FoldLengthNode(Program& program, Unit& unit, const Expr& e, const LocalNames* locals) -> LengthFold
{
    Source* sourcePtr = ActiveUnitSource(unit);
    if (!sourcePtr)
    {
        return {};
    }
    auto& source = *sourcePtr;
    const auto k_Invalid = [&](const std::string& what)
    {
        RecordThreadStop(source, "E0501", "invalid array length arithmetic: " + what, e.m_Span);
    };
    using Bits = unsigned _BitInt(256);
    const Wide k_Limit = static_cast<Wide>((Bits{1} << 64U) - 1);
    switch (e.m_Kind)
    {
    case Expr::Kind::Integer:
    {
        if (e.m_Literal == Expr::Literal::Text || e.m_Literal == Expr::Literal::Bytes ||
            e.m_Literal == Expr::Literal::CText || e.m_Literal == Expr::Literal::WText ||
            e.m_Literal == Expr::Literal::DirEntries)
        {
            RecordThreadStop(source, "E0102", "an array length must be an integer, not a string literal", e.m_Span);
            return {};
        }
        // HX1.4: a char / byte literal is not a count (its scalar was folded as
        // the length).
        if (e.m_Literal == Expr::Literal::Char || e.m_Literal == Expr::Literal::Byte)
        {
            RecordThreadStop(source, "E0102", "an array length must be an integer, not a character literal", e.m_Span);
            return {};
        }
        const auto& text = e.m_Text;
        unsigned base = 10;
        size_t at = 0;
        if (text.starts_with("0x") || text.starts_with("0b"))
        {
            base = text[1] == 'x' ? 16 : 2;
            at = 2;
        }
        if (at == text.size())
        {
            RecordThreadStop(source, "E0003", "integer literal requires digits", e.m_Span);
            return {};
        }
        Wide value = 0;
        bool previousDigit = false;
        for (; at < text.size(); ++at)
        {
            const char k_C = text[at];
            if (k_C == '_')
            {
                if (!previousDigit || at + 1 == text.size())
                {
                    RecordThreadStop(source, "E0003", "numeric separators must occur between digits", e.m_Span);
                    return {};
                }
                previousDigit = false;
                continue;
            }
            const unsigned k_Digit = k_C >= '0' && k_C <= '9'   ? static_cast<unsigned>(k_C - '0')
                                     : k_C >= 'a' && k_C <= 'f' ? static_cast<unsigned>(k_C - 'a' + 10)
                                     : k_C >= 'A' && k_C <= 'F' ? static_cast<unsigned>(k_C - 'A' + 10)
                                                                : 99;
            if (k_Digit >= base)
            {
                RecordThreadStop(source, "E0003", "invalid array length literal", e.m_Span);
                return {};
            }
            value = value * base + k_Digit;
            if (value > k_Limit)
            {
                k_Invalid("literal exceeds 2^64 - 1");
                return {};
            }
            previousDigit = true;
        }
        return {value, nullptr};
    }
    case Expr::Kind::Name:
    {
        if (const auto* p = ConstParameter(program, e.m_Text))
        {
            // D484: an instance's const argument; the template's own field check (a
            // parametric leaf) folds a placeholder 1 so `T[N]` checks its element
            // type once.
            if (!IsConstArgument(p->m_Type))
            {
                FoldPlaceholder() = true;
                return {1, MakeLengthName(p->m_Name, e.m_Span)};
            }
            const Wide k_Value = ConstArgumentValue(p->m_Type);
            if (k_Value < 0)
            {
                k_Invalid("const parameter '" + e.m_Text + "' is negative");
                return {};
            }
            return {k_Value, nullptr};
        }
        const auto k_Found = FindCheckedIntConstant(program, unit, e.m_Text, e.m_Span, locals, "array length", true);
        if (HasThreadBail() || !k_Found)
        {
            return {};
        }
        const Wide k_Value = *k_Found;
        if (k_Value < 0)
        {
            k_Invalid("constant '" + e.m_Text + "' is negative");
            return {};
        }
        return {k_Value, nullptr};
    }
    case Expr::Kind::Unary:
        if (e.m_Text == "-")
        {
            const bool k_Outer = std::exchange(FoldPlaceholder(), false);
            LengthFold child = FoldLengthNode(program, unit, *e.m_Args[0], locals);
            const bool k_Parametric = FoldPlaceholder();
            FoldPlaceholder() = k_Outer || k_Parametric;
            if (HasThreadBail())
            {
                return {};
            }
            if (child.m_Expr)
            {
                return {0, MakeLengthUnary("-", std::move(child.m_Expr), e.m_Span)};
            }
            if (child.m_Value != 0 && !k_Parametric)
            {
                k_Invalid("negative result");
                return {};
            }
            return {0, nullptr};
        }
        break;
    case Expr::Kind::Binary:
    {
        const auto& op = e.m_Text;
        if (op != "+" && op != "-" && op != "*" && op != "/")
        {
            break;
        }
        const bool k_Outer = std::exchange(FoldPlaceholder(), false);
        LengthFold a = FoldLengthNode(program, unit, *e.m_Args[0], locals);
        if (HasThreadBail())
        {
            FoldPlaceholder() = k_Outer;
            return {};
        }
        LengthFold b = FoldLengthNode(program, unit, *e.m_Args[1], locals);
        const bool k_Parametric = FoldPlaceholder();
        FoldPlaceholder() = k_Outer || k_Parametric;
        if (HasThreadBail())
        {
            return {};
        }
        if (a.m_Expr || b.m_Expr)
        {
            auto lhs = a.m_Expr ? std::move(a.m_Expr) : MakeLengthInt(a.m_Value, e.m_Args[0]->m_Span);
            auto rhs = b.m_Expr ? std::move(b.m_Expr) : MakeLengthInt(b.m_Value, e.m_Args[1]->m_Span);
            return {1, MakeLengthBinary(op, std::move(lhs), std::move(rhs), e.m_Span)};
        }
        if (k_Parametric)
        {
            return {1, nullptr};
        }
        return {EvalLengthBinary(a.m_Value, b.m_Value, op, k_Invalid), nullptr};
    }
    case Expr::Kind::Call:
        if (const auto k_Query = LayoutQueryName(program, unit, e))
        {
            // D671: struct fields and signatures resolve in these phases, so no
            // layout yet.
            if (program.m_CheckingPhase == Program::k_PhaseConstants ||
                program.m_CheckingPhase == Program::k_PhaseSignatures)
            {
                RecordThreadStop(source, "E0901",
                                 "memory::" + *k_Query +
                                     " in a struct field or signature array length is not "
                                     "implemented (fields resolve before layouts); use it in a "
                                     "body or a const item",
                                 e.m_Span);
                return {};
            }
            if (const auto* code = BuiltinArgumentError(e, 1))
            {
                RecordThreadStop(source, code, "memory::" + *k_Query + " takes one type argument", e.m_Span);
                return {};
            }
            const Type k_T = ResolveType(program, unit, (*e.m_TypeArgs)[0].m_Type, (*e.m_TypeArgs)[0].m_Span, locals);
            if (HasThreadBail())
            {
                return {};
            }
            if (*k_Query == "offset_of")
            {
                const uint64_t k_Offset = OffsetPath(program, unit, k_T, e);
                if (HasThreadBail())
                {
                    return {};
                }
                return {Wide(k_Offset), nullptr};
            }
            if (!e.m_Args.empty())
            {
                RecordThreadStop(source, "E0127", "memory::" + *k_Query + "<T>() takes no arguments", e.m_Span);
                return {};
            }
            Lowering::IrTypes types;
            std::set<std::string> open;
            const auto k_Laid = CheckedIrShape(types, program, k_T, open);
            if (!k_Laid)
            {
                RecordThreadStop(source, "E0102",
                                 "memory::" + *k_Query + "<" + DisplayDiagnosticType(program, k_T) +
                                     ">() is not a constant here (a sized, concrete "
                                     "type is needed)",
                                 e.m_Span);
                return {};
            }
            return {Wide(*k_Query == "size_of" ? types.AllocSize(*k_Laid) : types.Alignment(*k_Laid)), nullptr};
        }
        if (const Function* f = ReadyConstFn(program, unit, e.m_Text))
        {
            if (const auto k_Info = FindDeprecation(f->m_Annotations))
            {
                EmitDeprecationWarning(program, unit, source, e.m_Span, f->m_Name, *k_Info, f);
            }
            // L-7 slice 3: a const fn whose body is checked runs here (body-local
            // types).
            if (e.m_Args.size() != f->m_Parameters.size())
            {
                RecordThreadStop(source, "E0102",
                                 "const fn '" + f->m_Name + "' takes " + std::to_string(f->m_Parameters.size()) +
                                     " arguments",
                                 e.m_Span);
                return {};
            }
            std::vector<Wide> values;
            values.reserve(e.m_Args.size());
            for (const auto& arg : e.m_Args)
            {
                const LengthFold k_Folded = FoldLengthNode(program, unit, *arg, locals);
                if (HasThreadBail())
                {
                    return {};
                }
                if (k_Folded.m_Expr)
                {
                    RecordThreadStop(source, "E0901",
                                     "const fn calls in array lengths cannot depend on a const "
                                     "generic parameter yet",
                                     arg->m_Span);
                    return {};
                }
                values.push_back(k_Folded.m_Value);
            }
            // L-7 slice 6 review: a generic const fn (`u8[stride_of<T>()]`) runs
            // per instance with the same template-keyed resolver and hooks as const
            // items.
            std::vector<Type> typeArgs;
            const size_t k_Written = e.m_TypeArgs ? e.m_TypeArgs->size() : 0;
            if (k_Written != f->m_Generics.size())
            {
                RecordThreadStop(source, "E0102",
                                 "const fn '" + f->m_Name + "' takes " + std::to_string(f->m_Generics.size()) +
                                     " type argument" + (f->m_Generics.size() == 1 ? "" : "s") + ", got " +
                                     std::to_string(k_Written),
                                 e.m_Span);
                return {};
            }
            for (size_t i = 0; i < k_Written; ++i)
            {
                const auto& arg = (*e.m_TypeArgs)[i];
                if (arg.m_Value)
                {
                    RecordThreadStop(source, "E0102", "const fn '" + f->m_Name + "' takes types, not values",
                                     arg.m_Span);
                    return {};
                }
                auto resolved = ResolveType(program, unit, arg.m_Type, arg.m_Span, locals);
                if (HasThreadBail())
                {
                    return {};
                }
                typeArgs.push_back(std::move(resolved));
            }
            Lowering::IrTypes types;
            const auto k_Hooks = ConstGenericsOf(program, types, unit.m_Module.m_Name);
            const auto k_Outcome = ConstEval::Call(
                *f, values,
                [&](const Expr& call)
                {
                    return ConstCalleeOf(program, call, false);
                },
                &k_Hooks, std::move(typeArgs));
            if (!k_Outcome.m_Value)
            {
                RecordThreadStop(source, "E0835", "array length: " + k_Outcome.m_Error, e.m_Span);
                return {};
            }
            return {*k_Outcome.m_Value, nullptr};
        }
        [[fallthrough]];
    case Expr::Kind::MethodCall:
        RecordThreadStop(source, "E0901",
                         "array lengths call only a `const fn` whose body is checked "
                         "(a body-local "
                         "type); this call cannot run at compile time",
                         e.m_Span);
        return {};
    case Expr::Kind::Float:
    case Expr::Kind::Boolean:
    case Expr::Kind::Cast:
    case Expr::Kind::Initializer:
    case Expr::Kind::Member:
    case Expr::Kind::Null:
    case Expr::Kind::Present:
    case Expr::Kind::OptionalTest:
    case Expr::Kind::Borrow:
    case Expr::Kind::Dereference:
    case Expr::Kind::Move:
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
    case Expr::Kind::Length:
    case Expr::Kind::Subslice:
    case Expr::Kind::RawAddress:
    case Expr::Kind::PointerMethod:
        break;
    }
    RecordThreadStop(source, "E0102",
                     "array length must be a constant expression of integer literals, "
                     "const names and "
                     "+ - * /",
                     e.m_Span);
    return {};
}
auto FoldLengthValue(Program& program, Unit& unit, const Expr& e, const LocalNames* locals) -> Wide
{
    return FoldLengthNode(program, unit, e, locals).m_Value;
}
auto FoldLength(Program& program, Unit& unit, const Expr& e, const LocalNames* locals) -> uint64_t
{
    const PlaceholderScope k_PlaceholderScope;
    const Wide k_Value = FoldLengthValue(program, unit, e, locals);
    if (HasThreadBail())
    {
        return 0;
    }
    // Representation bound: lowering indexes and counts elements in i64.
    if (k_Value > Wide{INT64_MAX})
    {
        if (Source* errSrc = ActiveUnitSource(unit))
        {
            RecordThreadStop(*errSrc, "E0002", "array length exceeds 2^63 - 1 elements (64-bit signed index)",
                             e.m_Span);
        }
        return 0;
    }
    return static_cast<uint64_t>(k_Value);
}
auto ResolveArrayType(Program& program, Unit& unit, Type element, const Expr& lengthExpr, const LocalNames* locals)
    -> Type
{
    const PlaceholderScope k_PlaceholderScope;
    LengthFold folded = [&]
    {
        const AstArenaPauseGuard k_Pause;
        return FoldLengthNode(program, unit, lengthExpr, locals);
    }();
    if (HasThreadBail())
    {
        return Type{};
    }
    if (folded.m_Expr)
    {
        std::shared_ptr<const Expr> sharedExpr = ToSharedExpr(std::move(folded.m_Expr));
        Type made = Type::Array(std::move(element), 1, CanonicalLengthText(*sharedExpr));
        made.m_LengthExpr = std::move(sharedExpr);
        return made;
    }
    if (folded.m_Value > Wide{INT64_MAX})
    {
        if (Source* errSrc = ActiveUnitSource(unit))
        {
            RecordThreadStop(*errSrc, "E0002", "array length exceeds 2^63 - 1 elements (64-bit signed index)",
                             lengthExpr.m_Span);
        }
        return Type{};
    }
    return Type::Array(std::move(element), static_cast<uint64_t>(folded.m_Value));
}
auto ConstArgumentValue(const Type& t) -> Wide
{
    const std::string k_Text = t.m_Name.Str();
    const bool k_Negative = k_Text[0] == '-';
    Wide value = 0;
    for (size_t i = k_Negative ? 1 : 0; i < k_Text.size(); ++i)
    {
        value = value * 10 + (k_Text[i] - '0');
    }
    return k_Negative ? -value : value;
}
auto ConstArgumentText(Wide value) -> std::string
{
    const bool k_Negative = value < 0;
    if (k_Negative)
    {
        value = -value;
    }
    std::string digits;
    do
    {
        digits.insert(digits.begin(), static_cast<char>('0' + static_cast<int>(value % 10)));
        value /= 10;
    } while (value != 0);
    return k_Negative ? "-" + digits : digits;
}
auto CanonicalLengthText(const Expr& expr) -> std::string
{
    switch (expr.m_Kind)
    {
    case Expr::Kind::Integer:
        return expr.m_Constant ? ConstArgumentText(*expr.m_Constant) : expr.m_Text;
    case Expr::Kind::Name:
        return expr.m_Text;
    case Expr::Kind::Unary:
        return "(" + expr.m_Text + CanonicalLengthText(*expr.m_Args[0]) + ")";
    case Expr::Kind::Binary:
        return "(" + CanonicalLengthText(*expr.m_Args[0]) + " " + expr.m_Text + " " +
               CanonicalLengthText(*expr.m_Args[1]) + ")";
    case Expr::Kind::Float:
    case Expr::Kind::Boolean:
    case Expr::Kind::Call:
    case Expr::Kind::Cast:
    case Expr::Kind::Initializer:
    case Expr::Kind::Member:
    case Expr::Kind::Null:
    case Expr::Kind::Present:
    case Expr::Kind::OptionalTest:
    case Expr::Kind::Borrow:
    case Expr::Kind::Dereference:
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
    case Expr::Kind::Length:
    case Expr::Kind::Subslice:
    case Expr::Kind::RawAddress:
    case Expr::Kind::PointerMethod:
        return expr.m_Text;
    }
    return expr.m_Text;
}
auto RebuildArrayType(Type element, const Type& templateArray) -> Type
{
    if (!templateArray.m_LengthExpr)
    {
        return Type::Array(std::move(element), templateArray.m_Length, templateArray.m_LengthText);
    }
    Type made = Type::Array(std::move(element), 1, CanonicalLengthText(*templateArray.m_LengthExpr));
    made.m_LengthExpr = templateArray.m_LengthExpr;
    return made;
}
auto SubstituteArrayLength(const Program& program, Type element, const Type& arrayType,
                           const std::function<const Type*(std::string_view)>& lookup, Source* source, Span span)
    -> Type
{
    if (!arrayType.m_LengthExpr)
    {
        return Type::Array(std::move(element), arrayType.m_Length, arrayType.m_LengthText);
    }
    Source* errSource = source ? source : (!program.m_Units.empty() ? program.m_Units[0]->m_Source : nullptr);
    const Span k_UseSpan = (span.m_Start != 0 || span.m_End != 0) ? span : arrayType.m_LengthExpr->m_Span;
    LengthFold folded = [&]
    {
        const AstArenaPauseGuard k_Pause;
        return SubstituteLengthNode(*arrayType.m_LengthExpr, lookup, errSource);
    }();
    if (HasThreadBail())
    {
        return Type{};
    }
    if (folded.m_Expr)
    {
        std::shared_ptr<const Expr> sharedExpr = ToSharedExpr(std::move(folded.m_Expr));
        Type made = Type::Array(std::move(element), 1, CanonicalLengthText(*sharedExpr));
        made.m_LengthExpr = std::move(sharedExpr);
        return made;
    }
    if (folded.m_Value > Wide{INT64_MAX})
    {
        const std::string k_Msg = "array length exceeds 2^63 - 1 elements (64-bit signed index)";
        if (errSource)
        {
            RecordThreadStop(*errSource, "E0002", k_Msg, k_UseSpan);
            return Type{};
        }
        std::fprintf(stderr, "internal error: %s\n", k_Msg.c_str());
        std::fflush(stderr);
        std::abort();
    }
    return Type::Array(std::move(element), static_cast<uint64_t>(folded.m_Value));
}

} // namespace Agni
