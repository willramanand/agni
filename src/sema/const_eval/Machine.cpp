#include "sema/const_eval/Internal.hpp"

#include "model/TypeIdentity.hpp"
#include "sema/Reflection.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Agni::ConstEval::Internal
{
namespace
{

// Direct single IEEE-754 round-to-nearest-even conversion from Wide integer to
// target floating precision without intermediate double rounding.
auto WideToFloat(Wide value, const Type& target) -> double
{
    if (value == 0)
    {
        return 0.0;
    }
    const bool k_Neg = value < 0;
    const UnsignedWide k_Mag =
        k_Neg ? (UnsignedWide{0} - static_cast<UnsignedWide>(value)) : static_cast<UnsignedWide>(value);
    int precision = 53;
    int maxExp = 1023;
    if (target.m_Name == "f32")
    {
        precision = 24;
        maxExp = 127;
    }
    else if (target.m_Name == "f16")
    {
        precision = 11;
        maxExp = 15;
    }
    else if (target.m_Name == "bf16")
    {
        precision = 8;
        maxExp = 127;
    }
    int bitLen = 0;
    UnsignedWide tmp = k_Mag;
    while (tmp != 0)
    {
        tmp >>= 1U;
        ++bitLen;
    }
    double magFloat = 0.0;
    if (bitLen <= precision)
    {
        magFloat = static_cast<double>(static_cast<uint64_t>(k_Mag));
    }
    else
    {
        int shift = bitLen - precision;
        UnsignedWide sig = k_Mag >> static_cast<unsigned>(shift);
        const UnsignedWide k_Half = UnsignedWide{1} << static_cast<unsigned>(shift - 1);
        const UnsignedWide k_Mask = (UnsignedWide{1} << static_cast<unsigned>(shift)) - UnsignedWide{1};
        const UnsignedWide k_Rem = k_Mag & k_Mask;
        if (k_Rem > k_Half || (k_Rem == k_Half && (sig & UnsignedWide{1}) != 0))
        {
            ++sig;
            if (sig == (UnsignedWide{1} << static_cast<unsigned>(precision)))
            {
                sig >>= 1U;
                ++shift;
            }
        }
        if (shift + (precision - 1) > maxExp)
        {
            magFloat = std::numeric_limits<double>::infinity();
        }
        else
        {
            magFloat = std::ldexp(static_cast<double>(static_cast<uint64_t>(sig)), shift);
        }
    }
    return k_Neg ? -magFloat : magFloat;
}

} // namespace

auto Machine::SiteModule() const -> const std::string&
{
    if (m_SiteModuleOverride)
    {
        return *m_SiteModuleOverride;
    }
    static const std::string k_Empty;
    return m_Generics ? m_Generics->m_SiteModule : k_Empty;
}

auto Machine::FindMetaScope(int sym) const -> const Machine::MetaScope*
{
    for (auto it = m_MetaScopes.rbegin(); it != m_MetaScopes.rend(); ++it)
    {
        if (it->m_Symbol == sym)
        {
            return &(*it);
        }
    }
    return nullptr;
}

auto Machine::SubstituteMeta(const Type& t) const -> Type
{
    if (t.m_Form == Type::Form::Parameter)
    {
        for (auto it = m_MetaScopes.rbegin(); it != m_MetaScopes.rend(); ++it)
        {
            if (!it->m_ParamName.empty() && it->m_ParamName == t.m_Name)
            {
                return it->m_FieldType;
            }
        }
        return t;
    }
    if (t.m_Form == Type::Form::Array && t.m_Element)
    {
        return Type::Array(SubstituteMeta(*t.m_Element), t.m_Length, t.m_LengthText);
    }
    if ((t.m_Form == Type::Form::Optional || t.m_Form == Type::Form::SharedReference ||
         t.m_Form == Type::Form::MutableReference || t.m_Form == Type::Form::Pointer ||
         t.m_Form == Type::Form::ConstPointer || t.m_Form == Type::Form::Owner) &&
        t.m_Element)
    {
        return Type::Compose(t.m_Form, SubstituteMeta(*t.m_Element));
    }
    if (t.m_Form == Type::Form::Result && t.m_Element && t.m_Error)
    {
        return Type::Result(SubstituteMeta(*t.m_Element), SubstituteMeta(*t.m_Error));
    }
    return t;
}

auto Machine::Concrete(const Type& t) const -> Type
{
    if (m_Generics && m_Generics->m_Substitute)
    {
        if (m_MetaScopes.empty())
        {
            return m_InstanceOf ? m_Generics->m_Substitute(*m_InstanceOf, m_InstanceArgs, t) : t;
        }
        Function scopeFn;
        std::vector<Type> scopeArgs;
        const size_t k_OuterCount = m_InstanceOf ? m_InstanceOf->m_Generics.size() : 0;
        scopeFn.m_Generics.reserve(m_MetaScopes.size() + k_OuterCount);
        scopeArgs.reserve(m_MetaScopes.size() + k_OuterCount);
        for (auto it = m_MetaScopes.rbegin(); it != m_MetaScopes.rend(); ++it)
        {
            if ((it->m_Kind != MetaScope::Kind::StructField && it->m_Kind != MetaScope::Kind::VariantField) ||
                it->m_ParamName.empty())
            {
                continue;
            }
            GenericParam param = it->m_BoundParam;
            param.m_Name = it->m_ParamName;
            scopeFn.m_Generics.push_back(std::move(param));
            scopeArgs.push_back(it->m_FieldType);
        }
        if (m_InstanceOf)
        {
            for (size_t i = 0; i < m_InstanceOf->m_Generics.size() && i < m_InstanceArgs.size(); ++i)
            {
                scopeFn.m_Generics.push_back(m_InstanceOf->m_Generics[i]);
                scopeArgs.push_back(m_InstanceArgs[i]);
            }
        }
        if (!scopeFn.m_Generics.empty())
        {
            return m_Generics->m_Substitute(scopeFn, scopeArgs, t);
        }
        return t;
    }
    return SubstituteMeta(t);
}

void Machine::Fail(std::string why, Span at)
{
    if (!m_Failure)
    {
        m_Failure.emplace(std::move(why), at);
    }
}

// Charges `n` steps at once: an aggregate built or copied costs one step per scalar cell,
// so the step budget bounds memory and per-step work too.
auto Machine::Charge(uint64_t n, Span at) -> bool
{
    if (Failed())
    {
        return false;
    }
    if (n > ConstEval::k_StepBudget - m_Steps)
    {
        Fail("const fn evaluation ran over its budget of " + std::to_string(k_StepBudget) + " steps (an endless loop?)",
             at);
        return false;
    }
    m_Steps += n;
    return true;
}

auto Machine::Tick(Span at) -> bool
{
    return Charge(1, at);
}

auto Machine::Cells(const Value& v) -> uint64_t
{
    if (v.m_Text)
    {
        return std::max<uint64_t>(1, v.m_Text->size());
    }
    if (v.m_Parts.empty())
    {
        return 1;
    }
    uint64_t n = 0;
    for (const Value& part : v.m_Parts)
    {
        n += Cells(part);
    }
    return n;
}

// A copy of a local / place: an aggregate is charged by its scalar cells (a scalar's copy
// is in the read's own step).
auto Machine::Copied(const Value& v, Span at) -> Value
{
    if ((!v.m_Parts.empty() || v.m_Text.has_value()) && !Charge(Cells(v), at))
    {
        return {};
    }
    return v;
}

auto Machine::ZeroValue(const Type& t, Span at) -> Value
{
    if (!Tick(at))
    {
        return {};
    }
    if (t.m_Form == Type::Form::Array && t.m_Element && t.m_Length != Type::k_Unsized)
    {
        Value out;
        if (t.m_Length > 0)
        {
            const Value k_Elem = ZeroValue(*t.m_Element, at);
            if (Failed())
            {
                return {};
            }
            const uint64_t k_Each = Cells(k_Elem);
            if (k_Each > k_StepBudget / t.m_Length)
            {
                Charge(k_StepBudget + 1, at);
                return {};
            }
            if (!Charge(k_Each * t.m_Length, at))
            {
                return {};
            }
            out.m_Parts.assign(static_cast<size_t>(t.m_Length), k_Elem);
        }
        return out;
    }
    if (t.m_Form == Type::Form::Optional)
    {
        return Value{0};
    }
    if (m_Generics && m_Generics->m_AllowUninitRaw && (t.Pointer() || t.FnPointer()))
    {
        return Value{0};
    }
    if (t.m_Form == Type::Form::Named)
    {
        if (t.Integer() || t.Floating() || t.m_Name == "bool" || t.Character())
        {
            return Value{0};
        }
        if (t.StringView())
        {
            Value out;
            out.m_Text = "";
            return out;
        }
        if (m_Generics && m_Generics->m_Program)
        {
            const Program& prog = *m_Generics->m_Program;
            if (prog.m_Structures)
            {
                if (const auto k_It = prog.m_Structures->find(t.m_Name);
                    k_It != prog.m_Structures->end() && !k_It->second->m_CUnion)
                {
                    Value out;
                    out.m_Parts.reserve(k_It->second->m_Fields.size());
                    for (const auto& fld : k_It->second->m_Fields)
                    {
                        out.m_Parts.push_back(ZeroValue(fld.m_Type, at));
                        if (Failed())
                        {
                            return {};
                        }
                    }
                    return out;
                }
            }
            if (prog.m_Enumerations)
            {
                if (const auto k_It = prog.m_Enumerations->find(t.m_Name); k_It != prog.m_Enumerations->end())
                {
                    const auto& variants = k_It->second->m_Variants;
                    for (size_t vi = 0; vi < variants.size(); ++vi)
                    {
                        if (variants[vi].m_Inactive)
                        {
                            continue;
                        }
                        Value out{static_cast<Wide>(vi)};
                        out.m_Parts.reserve(variants[vi].m_Fields.size());
                        for (const auto& fld : variants[vi].m_Fields)
                        {
                            out.m_Parts.push_back(ZeroValue(fld.m_Type, at));
                            if (Failed())
                            {
                                return {};
                            }
                        }
                        return out;
                    }
                }
            }
        }
    }
    Fail("uninit_value<" + DisplayType(t) + ">() cannot run in const fn evaluation", at);
    return {};
}

auto Machine::Checked(Wide v, const Type& t, const std::string& op, Span at) -> Wide
{
    if (v < LowOf(t) || v > HighOf(t))
    {
        Fail("'" + op + "' overflows " + t.m_Name.Str() + " in const fn evaluation", at);
        return 0;
    }
    return v;
}

auto Machine::Binary(const Expr& e) -> Wide
{
    const std::string& op = e.m_Text;
    if (op == "&&" || op == "||")
    {
        const Wide k_A = EvalWideValue(*e.m_Args[0]);
        if (Failed())
        {
            return 0;
        }
        if ((op == "&&") == (k_A == 0))
        {
            return k_A != 0;
        }
        return EvalWideValue(*e.m_Args[1]) != 0;
    }
    const Wide k_A = EvalWideValue(*e.m_Args[0]);
    if (Failed())
    {
        return 0;
    }
    const Wide k_B = EvalWideValue(*e.m_Args[1]);
    if (Failed())
    {
        return 0;
    }
    const Type& t = e.m_Args[0]->m_Type;
    if (Floating(t))
    {
        return FloatBinary(e, FloatValue(k_A), FloatValue(k_B));
    }
    if (op == "==")
    {
        return k_A == k_B;
    }
    if (op == "!=")
    {
        return k_A != k_B;
    }
    if (op == "<")
    {
        return k_A < k_B;
    }
    if (op == "<=")
    {
        return k_A <= k_B;
    }
    if (op == ">")
    {
        return k_A > k_B;
    }
    if (op == ">=")
    {
        return k_A >= k_B;
    }
    if (op == "+%" || op == "-%" || op == "*%")
    {
        return Wrap(op == "+%" ? k_A + k_B : op == "-%" ? k_A - k_B : k_A * k_B, t);
    }
    if (op == "+")
    {
        return Checked(k_A + k_B, t, op, e.m_Span);
    }
    if (op == "-")
    {
        return Checked(k_A - k_B, t, op, e.m_Span);
    }
    if (op == "*")
    {
        // Operands fit 64 bits, so the 256-bit product is exact.
        return Checked(k_A * k_B, t, op, e.m_Span);
    }
    if (op == "/" || op == "%")
    {
        if (k_B == 0)
        {
            Fail("division by zero in const fn evaluation", e.m_Span);
            return 0;
        }
        return Checked(op == "/" ? k_A / k_B : k_A % k_B, t, op, e.m_Span);
    }
    using Bits = Agni::UnsignedWide;
    if (op == "<<" || op == ">>")
    {
        if (k_B < 0 || k_B >= t.Bits())
        {
            Fail("shift by " + std::to_string(static_cast<long long>(k_B)) + " out of range for " + t.m_Name.Str(),
                 e.m_Span);
            return 0;
        }
        const auto k_Shift = static_cast<unsigned>(k_B);
        if (op == "<<")
        {
            return Wrap(static_cast<Wide>(static_cast<Bits>(k_A) << k_Shift), t);
        }
        const Bits k_BitsA = static_cast<Bits>(k_A);
        return k_A >= 0 ? static_cast<Wide>(k_BitsA >> k_Shift) : static_cast<Wide>(~((~k_BitsA) >> k_Shift));
    }
    if (op == "&")
    {
        return static_cast<Wide>(static_cast<Bits>(k_A) & static_cast<Bits>(k_B));
    }
    if (op == "|")
    {
        return static_cast<Wide>(static_cast<Bits>(k_A) | static_cast<Bits>(k_B));
    }
    if (op == "^")
    {
        return static_cast<Wide>(static_cast<Bits>(k_A) ^ static_cast<Bits>(k_B));
    }
    Fail("operator '" + op + "' is not supported in const fn evaluation", e.m_Span);
    return 0;
}

auto Machine::FloatBinary(const Expr& e, double a, double b) -> Wide
{
    const std::string& op = e.m_Text;
    if (op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=")
    {
        return op == "=="   ? a == b
               : op == "!=" ? a != b
               : op == "<"  ? a < b
               : op == "<=" ? a <= b
               : op == ">"  ? a > b
                            : a >= b;
    }
    if (op == "+" || op == "-" || op == "*" || op == "/" || op == "%")
    {
        const double k_R = op == "+"   ? a + b
                           : op == "-" ? a - b
                           : op == "*" ? a * b
                           : op == "/" ? a / b
                                       : std::fmod(a, b);
        return Encode(k_R, e.m_Type);
    }
    Fail("operator '" + op + "' is not supported on floats in const fn evaluation", e.m_Span);
    return 0;
}

auto Machine::EvalWideValue(const Expr& e) -> Wide
{
    return Eval(e).m_Bits;
}

// L-7 slice 4b: capture a stable symbol + field/index path so evaluating later operands
// cannot invalidate a raw element pointer or replay index side effects.
auto Machine::CapturePlace(const Expr& e) -> std::optional<PlacePath>
{
    if (e.m_Kind == Expr::Kind::Name)
    {
        if (m_Locals && m_Locals->contains(e.m_Symbol))
        {
            return PlacePath{e.m_Symbol, {}};
        }
        return std::nullopt;
    }
    if ((e.m_Kind == Expr::Kind::Member || e.m_Kind == Expr::Kind::Index) && !e.m_Args.empty() && e.m_Args[0])
    {
        std::optional<PlacePath> path = CapturePlace(*e.m_Args[0]);
        if (Failed() || !path)
        {
            return std::nullopt;
        }
        const bool k_IsIndex = e.m_Kind == Expr::Kind::Index;
        if (k_IsIndex && (e.m_Args.size() < 2 || !e.m_Args[1]))
        {
            Fail("this index has no value in const fn evaluation", e.m_Span);
            return std::nullopt;
        }
        const Wide k_At =
            k_IsIndex ? EvalWideValue(*e.m_Args[1]) : (e.m_FieldIndices.empty() ? Wide{-1} : Wide(e.m_FieldIndices[0]));
        if (Failed())
        {
            return std::nullopt;
        }
        const Value* base = ResolvePlace(*path);
        if (Failed() || !base)
        {
            return std::nullopt;
        }
        if (k_At < 0 || k_At >= Wide(base->m_Parts.size()))
        {
            if (k_IsIndex)
            {
                Fail("index " + std::to_string(static_cast<long long>(k_At)) + " out of bounds for length " +
                         std::to_string(base->m_Parts.size()) + " in const fn evaluation",
                     e.m_Span);
                return std::nullopt;
            }
            Fail("this field has no value in const fn evaluation", e.m_Span);
            return std::nullopt;
        }
        path->m_Steps.push_back(PlaceStep{static_cast<size_t>(k_At), k_IsIndex, e.m_Span});
        return path;
    }
    return std::nullopt;
}

auto Machine::ResolvePlace(const PlacePath& path) -> Value*
{
    if (!m_Locals)
    {
        return nullptr;
    }
    const auto k_Found = m_Locals->find(path.m_Symbol);
    if (k_Found == m_Locals->end())
    {
        return nullptr;
    }
    Value* cur = &k_Found->second;
    for (const PlaceStep& step : path.m_Steps)
    {
        if (step.m_Index >= cur->m_Parts.size())
        {
            if (step.m_IsIndex)
            {
                Fail("index " + std::to_string(step.m_Index) + " out of bounds for length " +
                         std::to_string(cur->m_Parts.size()) + " in const fn evaluation",
                     step.m_Span);
            }
            else
            {
                Fail("this field has no value in const fn evaluation", step.m_Span);
            }
            return nullptr;
        }
        cur = &cur->m_Parts[step.m_Index];
    }
    return cur;
}

// L-7 slice 4b: the local a place chain (`x`, `x.f`, `x[i].g`) names, or nullptr when `e`
// is no place rooted at a local. Index operands run (and are bounds-checked) here.
auto Machine::Place(const Expr& e) -> Value*
{
    const std::optional<PlacePath> k_Path = CapturePlace(e);
    if (Failed() || !k_Path)
    {
        return nullptr;
    }
    return ResolvePlace(*k_Path);
}

// The field / element of aggregate `base` that Member / Index `e` selects.
auto Machine::Part(Value& base, const Expr& e) -> Value*
{
    const Wide k_At = e.m_Kind == Expr::Kind::Member ? Wide(e.m_FieldIndices.empty() ? -1 : Wide(e.m_FieldIndices[0]))
                                                     : EvalWideValue(*e.m_Args[1]);
    if (Failed())
    {
        return nullptr;
    }
    if (k_At < 0 || k_At >= Wide(base.m_Parts.size()))
    {
        if (e.m_Kind == Expr::Kind::Index)
        {
            Fail("index " + std::to_string(static_cast<long long>(k_At)) + " out of bounds for length " +
                     std::to_string(base.m_Parts.size()) + " in const fn evaluation",
                 e.m_Span);
            return nullptr;
        }
        Fail("this field has no value in const fn evaluation", e.m_Span);
        return nullptr;
    }
    return &base.m_Parts[static_cast<size_t>(k_At)];
}

auto Machine::Aggregate(const Expr& e) -> Value
{
    Value out;
    if (e.m_Kind == Expr::Kind::ArrayRepeat)
    {
        const Type k_ArrayType = (m_Generics && m_Generics->m_Substitute) ? Concrete(e.m_Type) : e.m_Type;
        if (k_ArrayType.m_Form != Type::Form::Array || k_ArrayType.m_LengthExpr ||
            k_ArrayType.m_Length == Type::k_Unsized)
        {
            Fail("array repeat length could not be resolved in const fn evaluation", e.m_Span);
            return {};
        }
        const Value k_Element = Eval(*e.m_Args[0]);
        if (Failed())
        {
            return {};
        }
        // Every scalar cell of the result counts against the budget before anything is
        // allocated: nested repeats multiply, so `[[[0u8; 1000]; 1000]; 1000]` fails here
        // instead of allocating 1e9 cells.
        const uint64_t k_Each = Cells(k_Element);
        if (k_ArrayType.m_Length != 0 && k_Each > k_StepBudget / k_ArrayType.m_Length)
        {
            Charge(k_StepBudget + 1, e.m_Span); // the product alone is over the budget
            return {};
        }
        if (!Charge(k_Each * k_ArrayType.m_Length, e.m_Span))
        {
            return {};
        }
        out.m_Parts.assign(static_cast<size_t>(k_ArrayType.m_Length), k_Element);
        return out;
    }
    if (e.m_Kind == Expr::Kind::Initializer && e.m_UpdateBase)
    {
        std::vector<Value> overrides;
        overrides.reserve(e.m_Args.size());
        for (const auto& arg : e.m_Args)
        {
            overrides.push_back(Eval(*arg));
            if (Failed())
            {
                return {};
            }
        }
        out = Eval(*e.m_UpdateBase);
        if (Failed())
        {
            return {};
        }
        for (size_t i = 0; i < e.m_Args.size(); ++i)
        {
            const size_t k_At = e.m_FieldIndices[i];
            if (k_At >= out.m_Parts.size())
            {
                Fail("copy update field index out of range in const fn evaluation", e.m_Span);
                return {};
            }
            out.m_Parts[k_At] = std::move(overrides[i]);
        }
        return out;
    }
    out.m_Parts.resize(e.m_Args.size());
    for (size_t i = 0; i < e.m_Args.size(); ++i)
    {
        const size_t k_At = e.m_Kind == Expr::Kind::Initializer ? e.m_FieldIndices[i] : i;
        if (k_At >= out.m_Parts.size())
        {
            Fail("a `c union` value cannot run in const fn evaluation", e.m_Span);
            return {};
        }
        out.m_Parts[k_At] = Eval(*e.m_Args[i]);
        if (Failed())
        {
            return {};
        }
    }
    return out;
}

auto Machine::Eval(const Expr& e) -> Value
{
    if (!Tick(e.m_Span))
    {
        return {};
    }
    if (e.m_Constant)
    {
        return *e.m_Constant;
    }
    if (e.m_FloatingConstant)
    {
        return Encode(*e.m_FloatingConstant, e.m_Type);
    }
    switch (e.m_Kind)
    {
    case Expr::Kind::Integer:
        if (e.m_Literal == Expr::Literal::Text && e.m_Type.StringView())
        {
            if (!Charge(std::max<uint64_t>(1, e.m_Text.size()), e.m_Span))
            {
                return {};
            }
            Value v;
            v.m_Text = e.m_Text;
            return v;
        }
        break;
    case Expr::Kind::Boolean:
        return Value{Wide{e.m_Text == "true" ? 1 : 0}};
    case Expr::Kind::Null:
        return Value{0};
    case Expr::Kind::OptionalTest:
        if (e.m_Args.size() == 1 && e.m_Args[0])
        {
            const bool k_Present = Eval(*e.m_Args[0]).m_Bits != 0;
            if (Failed())
            {
                return {};
            }
            return Value{Wide{(e.m_Text == "!=" ? k_Present : !k_Present) ? 1 : 0}};
        }
        break;
    case Expr::Kind::Present:
        if (e.m_Args.size() == 1 && e.m_Args[0])
        {
            Value v(1);
            v.m_Parts.push_back(Eval(*e.m_Args[0]));
            if (Failed())
            {
                return {};
            }
            return v;
        }
        break;
    case Expr::Kind::PlaceValue:
        if (e.m_Args.empty() && m_PlacePath)
        {
            const Value* target = ResolvePlace(*m_PlacePath);
            if (Failed() || !target)
            {
                return {};
            }
            return Copied(*target, e.m_Span);
        }
        if (e.m_Args.size() == 1)
        {
            return Eval(*e.m_Args[0]);
        }
        break;
    case Expr::Kind::Name:
        if (const Value* local = Place(e))
        {
            return Copied(*local, e.m_Span);
        }
        if (e.m_BoundInterface && m_Generics && m_Generics->m_Program)
        {
            const auto k_Dot = e.m_Text.find('.');
            if (k_Dot != std::string::npos)
            {
                Type param{e.m_Text.substr(0, k_Dot)};
                param.m_Form = Type::Form::Parameter;
                const Type k_Self = Concrete(param);
                if (k_Self.m_Form == Type::Form::Parameter)
                {
                    Fail("unresolved associated constant '" + e.m_Text + "'", e.m_Span);
                    return {};
                }
                const Program& prog = *m_Generics->m_Program;
                std::string key;
                if (k_Self.m_Form == Type::Form::Optional)
                {
                    key = "Option";
                }
                else if (k_Self.m_Form == Type::Form::Result)
                {
                    key = "Result";
                }
                else if (k_Self.Slice() && k_Self.m_Form == Type::Form::SharedReference)
                {
                    key = "Slice";
                }
                else if (prog.m_Structures)
                {
                    if (const auto k_Sit = prog.m_Structures->find(k_Self.m_Name);
                        k_Sit != prog.m_Structures->end() && k_Sit->second && k_Sit->second->m_InstanceOf)
                    {
                        key = k_Sit->second->m_InstanceOf->m_Type.m_Name.Str();
                    }
                }
                if (key.empty() && prog.m_Enumerations)
                {
                    if (const auto k_Eit = prog.m_Enumerations->find(k_Self.m_Name);
                        k_Eit != prog.m_Enumerations->end() && k_Eit->second && k_Eit->second->m_InstanceOf)
                    {
                        key = k_Eit->second->m_InstanceOf->m_Type.m_Name.Str();
                    }
                }
                if (key.empty())
                {
                    key = k_Self.m_Name.Str();
                }
                const auto k_Table = prog.m_AssociatedConsts.find({e.m_BoundInterface, key});
                const auto k_Name = e.m_Text.substr(k_Dot + 1);
                const Constant* given = nullptr;
                if (k_Table != prog.m_AssociatedConsts.end())
                {
                    if (const auto k_Cit = k_Table->second.find(k_Name); k_Cit != k_Table->second.end())
                    {
                        given = k_Cit->second;
                    }
                }
                if (!given || !given->m_Expr)
                {
                    Fail("no associated constant '" + k_Name + "' of " + DisplayType(k_Self), e.m_Span);
                    return {};
                }
                if (given->m_Expr->m_Constant)
                {
                    return Value{*given->m_Expr->m_Constant};
                }
                if (given->m_Expr->m_FloatingConstant)
                {
                    return Encode(*given->m_Expr->m_FloatingConstant, given->m_Expr->m_Type);
                }
                if (++m_Depth > k_DepthBudget)
                {
                    --m_Depth;
                    Fail("const eval nested deeper than " + std::to_string(k_DepthBudget) + " (cyclic constant?)",
                         e.m_Span);
                    return {};
                }
                std::unordered_map<int, ConstEval::Value> emptyLocals;
                const ScopeGuard k_Guard{*this,
                                         m_Locals,
                                         m_PlacePath,
                                         std::move(m_MetaScopes),
                                         m_InstanceOf,
                                         std::move(m_InstanceArgs),
                                         std::move(m_SiteModuleOverride)};
                m_Locals = &emptyLocals;
                m_PlacePath = nullptr;
                m_MetaScopes.clear();
                m_InstanceOf = nullptr;
                m_InstanceArgs.clear();
                m_SiteModuleOverride.reset();
                for (const auto& unit : prog.m_Units)
                {
                    if (!unit)
                    {
                        continue;
                    }
                    const auto& consts = unit->m_Module.m_Constants;
                    if (std::ranges::any_of(consts,
                                            [&](const Constant& c)
                                            {
                                                return &c == given;
                                            }))
                    {
                        m_SiteModuleOverride = unit->m_Module.m_Name;
                        break;
                    }
                }
                return Eval(*given->m_Expr);
            }
        }
        // FR-91: resolve const generic parameters of the enclosing generic function or type.
        if (e.m_Symbol == -1 && e.m_LinkName.Empty() && e.m_DynSlot != Expr::k_FnPointerSlot && !e.m_BoundInterface &&
            m_InstanceOf)
        {
            for (size_t i = 0; i < m_InstanceOf->m_Generics.size() && i < m_InstanceArgs.size(); ++i)
            {
                const auto& gp = m_InstanceOf->m_Generics[i];
                if (gp.m_ConstType && gp.m_Name == e.m_Text && IsConstArgument(m_InstanceArgs[i]))
                {
                    const std::string k_Text = m_InstanceArgs[i].m_Name.Str();
                    const bool k_Negative = k_Text[0] == '-';
                    bool valid = k_Text.size() > (k_Negative ? 1U : 0U);
                    Wide value = 0;
                    for (size_t pos = k_Negative ? 1 : 0; pos < k_Text.size() && valid; ++pos)
                    {
                        const char k_Ch = k_Text[pos];
                        if (k_Ch < '0' || k_Ch > '9')
                        {
                            valid = false;
                            break;
                        }
                        value = value * 10 + static_cast<Wide>(k_Ch - '0');
                    }
                    if (valid)
                    {
                        return Value{k_Negative ? -value : value};
                    }
                }
            }
        }
        break;
    case Expr::Kind::Move:
    case Expr::Kind::Temporary: // the checker's slot for an rvalue base (`f().xs[i]`)
        if (e.m_Args.size() == 1 && e.m_Args[0])
        {
            return Eval(*e.m_Args[0]);
        }
        break;
    case Expr::Kind::Member:
    case Expr::Kind::Index:
    {
        if (e.m_Args.empty() || !e.m_Args[0])
        {
            break;
        }
        // A local's field / element reads in place; any other base (a call result, a
        // literal) is evaluated first.
        if (const Value* at = Place(e))
        {
            return Copied(*at, e.m_Span);
        }
        if (Failed())
        {
            return {};
        }
        Value base = Eval(*e.m_Args[0]);
        if (Failed())
        {
            return {};
        }
        Value* elem = Part(base, e);
        return elem ? std::move(*elem) : Value{};
    }

    case Expr::Kind::Initializer:
    case Expr::Kind::ArrayLiteral:
    case Expr::Kind::ArrayRepeat:
        return Aggregate(e);
    case Expr::Kind::Unary:
    {
        const Wide k_A = EvalWideValue(*e.m_Args[0]);
        if (Failed())
        {
            return {};
        }
        if (e.m_Text == "!")
        {
            return Value{Wide{k_A == 0 ? 1 : 0}};
        }
        if (e.m_Text == "-")
        {
            return Floating(e.m_Type) ? Encode(-FloatValue(k_A), e.m_Type) : Checked(-k_A, e.m_Type, "-", e.m_Span);
        }
        if (e.m_Text == "~")
        {
            using Bits = Agni::UnsignedWide;
            return Wrap(static_cast<Wide>(~static_cast<Bits>(k_A)), e.m_Type);
        }
        break;
    }
    case Expr::Kind::Binary:
        return Binary(e);
    case Expr::Kind::Cast:
        if (Scalar(e.m_Type) && Scalar(e.m_Args[0]->m_Type))
        {
            const Wide k_A = EvalWideValue(*e.m_Args[0]);
            if (Failed())
            {
                return {};
            }
            const bool k_FromFloat = Floating(e.m_Args[0]->m_Type);
            if (Floating(e.m_Type))
            {
                if (k_FromFloat)
                {
                    return Encode(FloatValue(k_A), e.m_Type);
                }
                const double k_Rounded = WideToFloat(k_A, e.m_Type);
                if (!std::isfinite(k_Rounded) && (e.m_Type.m_Name == "f32" || e.m_Type.Half()))
                {
                    Fail("'as' of integer overflows " + e.m_Type.m_Name.Str() + " in const fn evaluation", e.m_Span);
                    return {};
                }
                return Encode(k_Rounded, e.m_Type);
            }
            if (k_FromFloat)
            {
                // Spec section 5: float -> integer `as` truncates toward zero, then traps
                // on NaN, infinities and out-of-range values.
                const double k_F = std::trunc(FloatValue(k_A));
                if (!std::isfinite(k_F) || k_F >= 0x1p64 || k_F < -0x1p63)
                {
                    Fail("'as' of " + std::to_string(FloatValue(k_A)) + " overflows " + e.m_Type.m_Name.Str() +
                             " in const fn evaluation",
                         e.m_Span);
                    return {};
                }
                const Wide k_Whole = k_F < 0 ? Wide(static_cast<int64_t>(k_F)) : Wide(static_cast<uint64_t>(k_F));
                return Checked(k_Whole, e.m_Type, "as", e.m_Span);
            }
            // Spec section 5: integer `as` is a checked conversion (traps when out of range).
            return e.m_Type.m_Name == "bool" ? Wide(k_A != 0) : Checked(k_A, e.m_Type, "as", e.m_Span);
        }
        break;
    case Expr::Kind::Call:
        if (IsStdMetaBuiltin(e, m_Generics ? m_Generics->m_Program : nullptr))
        {
            return MetaCall(e);
        }
        if (const Function* f = m_Resolve(e))
        {
            std::vector<Value> args;
            args.reserve(e.m_Args.size());
            for (const auto& arg : e.m_Args)
            {
                args.push_back(Eval(*arg));
                if (Failed())
                {
                    return {};
                }
            }
            std::vector<Type> typeArgs;
            if (!f->m_Generics.empty())
            {
                if (!m_Generics || !e.m_InstanceCall)
                {
                    Fail("a generic const fn call cannot run here at compile time", e.m_Span);
                    return {};
                }
                for (const Type& t : e.m_InstanceCall->m_Args)
                {
                    typeArgs.push_back(Concrete(t));
                }
            }
            return Invoke(*f, std::move(args), e.m_Span, std::move(typeArgs));
        }
        break;
    case Expr::Kind::PointerMethod:
        // L-7 slice 6: a layout query over a type parameter, answered per instance.
        if (e.m_LayoutQuery && m_Generics && (e.m_Text == "size_of" || e.m_Text == "align_of"))
        {
            if (const auto k_Laid = m_Generics->m_Layout(e.m_Text, Concrete(e.m_CastType)))
            {
                return *k_Laid;
            }
        }
        if (e.m_Text == "uninit_value")
        {
            const Type k_Target = m_Generics ? Concrete(e.m_CastType) : e.m_CastType.Get();
            return ZeroValue(k_Target, e.m_Span);
        }
        if (e.m_Text == "type_id")
        {
            const Type k_Target = m_Generics ? Concrete(e.m_CastType) : e.m_CastType.Get();
            if (k_Target.m_Form == Type::Form::Parameter)
            {
                Fail("type_id over an unresolved type parameter cannot run at compile time", e.m_Span);
                return {};
            }
            const auto [k_Hi, k_Lo] = ReflectTypeId(k_Target);
            Value out;
            out.m_Parts.emplace_back(Wide(k_Hi));
            out.m_Parts.emplace_back(Wide(k_Lo));
            return out;
        }
        if (e.m_Text == "meta_has_hidden")
        {
            if (!m_Generics || !m_Generics->m_Program)
            {
                Fail("meta::has_hidden cannot run here at compile time", e.m_Span);
                return {};
            }
            return MetaHasHidden(*m_Generics->m_Program, Concrete(e.m_CastType), SiteModule()) ? Wide{1} : Wide{0};
        }
        if (e.m_Text == "meta_fn_annotation" || e.m_Text == "meta_fn_has_annotation")
        {
            if (!m_Generics || !m_Generics->m_Program)
            {
                Fail("meta::annotation cannot run here at compile time", e.m_Span);
                return {};
            }
            const Type k_Ann = Concrete(e.m_CastType);
            const std::vector<UserAnnotation>* list = nullptr;
            for (const auto& unit : m_Generics->m_Program->m_Units)
            {
                for (const auto& fnItem : unit->m_Module.m_Functions)
                {
                    if (fnItem.m_LinkName == e.m_LinkName)
                    {
                        list = &fnItem.m_UserAnnotations;
                        break;
                    }
                }
                if (list)
                {
                    break;
                }
            }
            return AnnotationLookup(list, k_Ann, e.m_Text == "meta_fn_has_annotation");
        }
        if (e.m_Text == "distinct_repr" && e.m_Args.size() == 1 && e.m_Args[0])
        {
            Value v = Eval(*e.m_Args[0]);
            if (Failed())
            {
                return {};
            }
            const Type k_From = m_Generics ? Concrete(e.m_Args[0]->m_Type) : e.m_Args[0]->m_Type;
            if (m_Generics && m_Generics->m_Program && m_Generics->m_Program->m_Enumerations &&
                k_From.m_Form == Type::Form::Named)
            {
                if (const auto k_En = m_Generics->m_Program->m_Enumerations->find(k_From.m_Name);
                    k_En != m_Generics->m_Program->m_Enumerations->end() && k_En->second->HasBackingInt())
                {
                    const auto k_Idx = static_cast<size_t>(v.m_Bits);
                    if (k_Idx < k_En->second->m_Variants.size())
                    {
                        return Value{k_En->second->m_Variants[k_Idx].m_DiscriminantValue};
                    }
                }
            }
            return v;
        }
        if (e.m_Text == "enum_from_raw" && e.m_Args.size() == 1 && e.m_Args[0])
        {
            const Wide k_Raw = EvalWideValue(*e.m_Args[0]);
            if (Failed())
            {
                return {};
            }
            if (!m_Generics || !m_Generics->m_Program || !m_Generics->m_Program->m_Enumerations)
            {
                Fail("enum from_raw cannot run here at compile time", e.m_Span);
                return {};
            }
            const Type k_Target = m_Generics ? Concrete(e.m_CastType) : e.m_CastType.Get();
            const auto k_En = m_Generics->m_Program->m_Enumerations->find(k_Target.m_Name);
            if (k_En == m_Generics->m_Program->m_Enumerations->end())
            {
                Fail("enum from_raw target was not resolved at compile time", e.m_Span);
                return {};
            }
            for (size_t i = 0; i < k_En->second->m_Variants.size(); ++i)
            {
                const auto& var = k_En->second->m_Variants[i];
                if (!var.m_Inactive && var.m_HasDiscriminant && var.m_DiscriminantValue == k_Raw)
                {
                    Value out(1);
                    out.m_Parts.emplace_back(Wide{i});
                    return out;
                }
            }
            return Value{0};
        }
        break;
    case Expr::Kind::Variant:
    {
        // RF2.d.6 (D1098): an enum value = its tag in `bits`, payload fields in `parts`
        // (declared field order).
        if (e.m_Symbol < 0)
        {
            break;
        }
        Value v(Wide{e.m_Symbol});
        v.m_Parts.resize(e.m_Args.size());
        for (size_t i = 0; i < e.m_Args.size() && i < e.m_FieldIndices.size(); ++i)
        {
            if (e.m_FieldIndices[i] >= v.m_Parts.size())
            {
                Fail("invalid enum variant field index in const fn evaluation", e.m_Span);
                return {};
            }
            v.m_Parts[e.m_FieldIndices[i]] = Eval(*e.m_Args[i]);
            if (Failed())
            {
                return {};
            }
        }
        return v;
    }
    case Expr::Kind::Match:
        if (const MatchArm* arm = Select(e); arm && arm->m_Expr)
        {
            if (arm->m_Body)
            { // D1107: an `if` arm's straight-line statements first
                for (const auto& st : arm->m_Body->m_Statements)
                {
                    const Flow k_Flow = Statement(*st);
                    if (Failed())
                    {
                        return {};
                    }
                    if (k_Flow != Flow::Normal)
                    {
                        Fail("this `if` arm leaves in const fn evaluation", st->m_Span);
                        return {};
                    }
                }
            }
            return Eval(*arm->m_Expr);
        }
        if (!Failed())
        {
            Fail("this match arm has no value in const fn evaluation", e.m_Span);
        }
        return {};
    case Expr::Kind::Float:
    case Expr::Kind::Borrow:
    case Expr::Kind::Dereference:
    case Expr::Kind::MethodCall:
    case Expr::Kind::New:
    case Expr::Kind::Try:
    case Expr::Kind::Await:
    case Expr::Kind::Length:
    case Expr::Kind::Subslice:
    case Expr::Kind::RawAddress:
        break;
    }
    Fail("this expression is not a compile-time value", e.m_Span);
    return {};
}

// RF2.d.6 (D1098): the arm a match over an enum / integer value takes, its bindings set
// (payload fields copied into locals) and its guard true.
auto Machine::Select(const Expr& e) -> const MatchArm*
{
    if (e.m_Args.empty() || !e.m_Args[0])
    {
        Fail("this match cannot run in const fn evaluation", e.m_Span);
        return nullptr;
    }
    const Value k_Scrutinee = Eval(*e.m_Args[0]);
    if (Failed())
    {
        return nullptr;
    }
    const Type& scrutType = e.m_Args[0]->m_Type.Reference() ? *e.m_Args[0]->m_Type.m_Element : e.m_Args[0]->m_Type;
    if (e.m_Text == "if let" && scrutType.m_Form == Type::Form::Optional && e.m_Arms.size() == 2)
    {
        if (k_Scrutinee.m_Bits != 0 && !k_Scrutinee.m_Parts.empty())
        {
            const MatchArm& thenArm = *e.m_Arms[0];
            if (!thenArm.m_Symbols.empty() && thenArm.m_Symbols[0] >= 0)
            {
                Value inner = Copied(k_Scrutinee.m_Parts[0], thenArm.m_Span);
                if (Failed())
                {
                    return nullptr;
                }
                (*m_Locals)[thenArm.m_Symbols[0]] = std::move(inner);
            }
            return &thenArm;
        }
        return e.m_Arms[1].Get();
    }
    for (const auto& owned : e.m_Arms)
    {
        const MatchArm& arm = *owned;
        bool hit = arm.m_Wildcard;
        if (!hit && !arm.m_Values.empty())
        {
            for (const auto& pattern : arm.m_Values)
            {
                if (pattern.m_Low && pattern.m_Low->m_Kind == Expr::Kind::Integer &&
                    pattern.m_Low->m_Literal == Expr::Literal::Text)
                {
                    if (!k_Scrutinee.m_Text)
                    {
                        Fail("text match scrutinee has no string value in const fn evaluation", e.m_Args[0]->m_Span);
                        return nullptr;
                    }
                    const uint64_t k_Cost = k_Scrutinee.m_Text->size() == pattern.m_Low->m_Text.size()
                                                ? std::max<uint64_t>(1, k_Scrutinee.m_Text->size())
                                                : 1;
                    if (!Charge(k_Cost, pattern.m_Span))
                    {
                        return nullptr;
                    }
                    if (*k_Scrutinee.m_Text == pattern.m_Low->m_Text)
                    {
                        hit = true;
                        break;
                    }
                }
                else
                {
                    if (!Tick(pattern.m_Span))
                    {
                        return nullptr;
                    }
                    if (pattern.m_Low && pattern.m_Low->m_Constant &&
                        k_Scrutinee.m_Bits >= Wide(*pattern.m_Low->m_Constant) && k_Scrutinee.m_Bits <= pattern.Last())
                    {
                        hit = true;
                        break;
                    }
                }
            }
        }
        else if (!hit)
        {
            if (!Tick(arm.m_Span))
            {
                return nullptr;
            }
            hit = k_Scrutinee.m_Bits == static_cast<Wide>(arm.m_VariantIndex);
            for (size_t i = 0; hit && i < arm.m_Symbols.size(); ++i)
            {
                if (arm.m_Symbols[i] < 0 || i >= arm.m_FieldIndices.size() ||
                    arm.m_FieldIndices[i] >= k_Scrutinee.m_Parts.size())
                {
                    continue;
                }
                Value fieldVal = Copied(k_Scrutinee.m_Parts[arm.m_FieldIndices[i]], arm.m_Span);
                if (Failed())
                {
                    return nullptr;
                }
                (*m_Locals)[arm.m_Symbols[i]] = std::move(fieldVal);
            }
        }
        if (hit && (!arm.m_Guard || EvalWideValue(*arm.m_Guard) != 0))
        {
            if (Failed())
            {
                return nullptr;
            }
            return &arm;
        }
        if (Failed())
        {
            return nullptr;
        }
    }
    Fail("no match arm takes this value in const fn evaluation", e.m_Span);
    return nullptr;
}

auto Machine::Invoke(const Function& f, std::vector<Value> args, Span at, std::vector<Type> typeArgs) -> Value
{
    if (++m_Depth > k_DepthBudget)
    {
        --m_Depth;
        Fail("const fn evaluation nested deeper than " + std::to_string(k_DepthBudget) + " calls (endless recursion?)",
             at);
        return {};
    }
    std::unordered_map<int, Value> frame;
    for (size_t i = 0; i < f.m_Parameters.size() && i < args.size(); ++i)
    {
        frame[f.m_Parameters[i].m_Symbol] = std::move(args[i]);
    }
    // Caller field-loop bindings and callee generic arguments have separate lexical owners;
    // ScopeGuard clears and restores them on every exit path.
    const ScopeGuard k_Guard{
        *this,
        m_Locals,
        m_PlacePath,
        std::move(m_MetaScopes),
        m_InstanceOf,
        std::move(m_InstanceArgs),
        m_SiteModuleOverride,
    };
    m_Locals = &frame;
    m_PlacePath = nullptr;
    m_MetaScopes.clear();
    m_InstanceOf = f.m_Generics.empty() ? nullptr : &f;
    m_InstanceArgs = std::move(typeArgs);
    if (m_Generics && m_Generics->m_Program)
    {
        auto cached = m_FnSiteModules.find(&f);
        if (cached == m_FnSiteModules.end())
        {
            for (const auto& unit : m_Generics->m_Program->m_Units)
            {
                if (!unit)
                {
                    continue;
                }
                const auto& fns = unit->m_Module.m_Functions;
                const auto& synth = unit->m_Module.m_SynthesizedMethods;
                const bool k_InFns = std::ranges::any_of(fns,
                                                         [&](const Function& cand)
                                                         {
                                                             return &cand == &f;
                                                         });
                const bool k_InSynth = !k_InFns && std::ranges::any_of(synth,
                                                                       [&](const auto& cand)
                                                                       {
                                                                           return cand.get() == &f;
                                                                       });
                if (k_InFns || k_InSynth)
                {
                    cached = m_FnSiteModules.emplace(&f, unit->m_Module.m_Name).first;
                    break;
                }
            }
        }
        if (cached != m_FnSiteModules.end())
        {
            m_SiteModuleOverride = cached->second;
        }
    }
    const Flow k_Flow = f.m_Body ? Statement(*f.m_Body) : Flow::Normal;
    if (Failed())
    {
        return {};
    }
    if (k_Flow != Flow::Return)
    {
        Fail("const fn '" + f.m_Name + "' ended without returning a value", f.m_Span);
        return {};
    }
    return std::move(m_Returned);
}

auto Machine::Statements(const std::vector<S>& list) -> Flow
{
    for (const auto& st : list)
    {
        const Flow k_Flow = Statement(*st);
        if (Failed() || k_Flow != Flow::Normal)
        {
            return k_Flow;
        }
    }
    return Flow::Normal;
}

auto Machine::Statement(const Stmt& st) -> Flow
{
    if (!Tick(st.m_Span))
    {
        return Flow::Normal;
    }
    switch (st.m_Kind)
    {
    case Stmt::Kind::Block:
        return Statements(st.m_Statements);
    case Stmt::Kind::Binding:
    {
        Value bound = st.m_Expr ? Eval(*st.m_Expr) : Value{};
        if (Failed())
        {
            return Flow::Normal;
        }
        (*m_Locals)[st.m_Symbol] = std::move(bound);
        return Flow::Normal;
    }
    case Stmt::Kind::Expression:
        if (st.m_Expr)
        {
            EvalWideValue(*st.m_Expr);
        }
        return Flow::Normal;
    case Stmt::Kind::Assign:
    {
        // A local or a field / element chain of one (slice 4b). Capture a stable
        // symbol + field/index path so evaluating the RHS cannot dangle a raw element
        // pointer or replay index side effects.
        const std::optional<PlacePath> k_Path = CapturePlace(*st.m_Place);
        if (Failed())
        {
            return Flow::Normal;
        }
        if (!k_Path)
        {
            Fail("assignment target is not a local in const fn evaluation", st.m_Place->m_Span);
            return Flow::Normal;
        }
        // `x op= v` checked into `x = PlaceValue op v` (the empty PlaceValue = x's value).
        const PlacePath* saved = std::exchange(m_PlacePath, &(*k_Path));
        Value v = Eval(*st.m_Expr);
        m_PlacePath = saved;
        if (Failed())
        {
            return Flow::Normal;
        }
        Value* target = ResolvePlace(*k_Path);
        if (Failed())
        {
            return Flow::Normal;
        }
        if (!target)
        {
            Fail("assignment target is not a local in const fn evaluation", st.m_Place->m_Span);
            return Flow::Normal;
        }
        *target = std::move(v);
        return Flow::Normal;
    }
    case Stmt::Kind::If:
    {
        const Wide k_Cond = EvalWideValue(*st.m_Condition);
        if (Failed())
        {
            return Flow::Normal;
        }
        if (k_Cond != 0)
        {
            return st.m_Body ? Statement(*st.m_Body) : Flow::Normal;
        }
        return st.m_Otherwise ? Statement(*st.m_Otherwise) : Flow::Normal;
    }
    case Stmt::Kind::IfLet:
    {
        Value opt = Eval(*st.m_Condition);
        if (Failed())
        {
            return Flow::Normal;
        }
        if (opt.m_Bits != 0 && !opt.m_Parts.empty())
        {
            Value inner = Copied(opt.m_Parts[0], st.m_Span);
            if (Failed())
            {
                return Flow::Normal;
            }
            (*m_Locals)[st.m_Symbol] = std::move(inner);
            return st.m_Body ? Statement(*st.m_Body) : Flow::Normal;
        }
        return st.m_Otherwise ? Statement(*st.m_Otherwise) : Flow::Normal;
    }
    case Stmt::Kind::ConstFor:
        return ConstForStatement(st);
    case Stmt::Kind::While:
        while (true)
        {
            const Wide k_Cond = EvalWideValue(*st.m_Condition);
            if (Failed() || k_Cond == 0)
            {
                break;
            }
            const Flow k_Flow = st.m_Body ? Statement(*st.m_Body) : Flow::Normal;
            if (Failed())
            {
                break;
            }
            if (k_Flow == Flow::Break)
            {
                break;
            }
            if (k_Flow == Flow::Return)
            {
                return k_Flow;
            }
        }
        return Flow::Normal;
    case Stmt::Kind::Break:
        return Flow::Break;
    case Stmt::Kind::Continue:
        return Flow::Continue;
    case Stmt::Kind::Return:
    {
        Value val = st.m_Expr ? Eval(*st.m_Expr) : Value{};
        if (Failed())
        {
            return Flow::Normal;
        }
        m_Returned = std::move(val);
        return Flow::Return;
    }
    case Stmt::Kind::Match:
        if (st.m_Expr && st.m_Expr->m_Kind == Expr::Kind::Match)
        {
            const MatchArm* arm = Select(*st.m_Expr);
            if (Failed() || !arm)
            {
                return Flow::Normal;
            }
            if (arm->m_Body)
            {
                return Statement(*arm->m_Body);
            }
            if (arm->m_Expr)
            {
                Eval(*arm->m_Expr);
            }
            return Flow::Normal;
        }
        break;
    case Stmt::Kind::For:
    case Stmt::Kind::Defer:
    case Stmt::Kind::Discard:
        break;
    }
    Fail("this statement cannot run in const fn evaluation", st.m_Span);
    return Flow::Normal;
}

} // namespace Agni::ConstEval::Internal
