#pragma once

#include "ConstEval.hpp"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"
#include "source/Span.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Agni::ConstEval::Internal
{

inline auto LowOf(const Type& t) -> Wide
{
    if (t.m_Name == "bool" || !t.SignedInt())
    {
        return 0;
    }
    using Bits = Agni::UnsignedWide;
    const auto k_Bits = static_cast<unsigned>(t.Bits());
    return -static_cast<Wide>(Bits{1} << (k_Bits - 1U));
}

inline auto HighOf(const Type& t) -> Wide
{
    if (t.m_Name == "bool")
    {
        return 1;
    }
    using Bits = Agni::UnsignedWide;
    const auto k_Bits = static_cast<unsigned>(t.Bits());
    return t.SignedInt() ? static_cast<Wide>((Bits{1} << (k_Bits - 1U)) - 1)
                         : static_cast<Wide>((Bits{1} << k_Bits) - 1);
}

// Two's complement truncation to t's width (wrapping operators, `<<`, `~`).
inline auto Wrap(Wide v, const Type& t) -> Wide
{
    using Bits = Agni::UnsignedWide;
    const auto k_Bits = static_cast<unsigned>(t.Bits());
    const Bits k_Mask = (Bits{1} << k_Bits) - 1;
    const Bits k_R = static_cast<Bits>(v) & k_Mask;
    return t.SignedInt() && k_R > static_cast<Bits>(HighOf(t)) ? static_cast<Wide>(k_R - (Bits{1} << k_Bits))
                                                               : static_cast<Wide>(k_R);
}

inline auto Scalar(const Type& t) -> bool
{
    return t.m_Form == Type::Form::Named && (t.Integer() || t.Floating() || t.m_Name == "bool" || t.Character());
}

inline auto Floating(const Type& t) -> bool
{
    return t.m_Form == Type::Form::Named && t.Floating();
}

// L-7 slice 4b: what a Machine value may hold: scalars, `StringView` literals, sized arrays of them
// and named (struct) types. A struct's fields are not checked here: any value built in a body comes
// from the constructs the Subset admits, so a field the Machine cannot fill fails evaluation
// (E0835 at the constant), not the run-time fn.
inline auto Runnable(const Type& t, bool allowTypeParam = false) -> bool
{
    if (allowTypeParam && t.m_Form == Type::Form::Parameter)
    {
        return true;
    }
    if (t.m_Form == Type::Form::Array)
    {
        return t.m_Length != Type::k_Unsized && t.m_Element && Runnable(*t.m_Element, allowTypeParam);
    }
    if (t.m_Form == Type::Form::Optional)
    {
        return t.m_Element && Runnable(*t.m_Element, allowTypeParam);
    }
    return t.m_Form == Type::Form::Named && t.m_Name != "void" &&
           (Scalar(t) || t.StringView() || (!t.Integer() && !t.Floating()));
}

inline auto IsStdMetaBuiltin(const Expr& e, const Program* program = nullptr) -> bool
{
    if (e.m_Kind != Expr::Kind::Call || !e.m_InstanceCall || !e.m_InstanceCall->m_Generic ||
        !e.m_InstanceCall->m_Generic->m_Builtin)
    {
        return false;
    }
    const Function* g = e.m_InstanceCall->m_Generic;
    return (program ? program->BuiltinFamily(*g) : g->BoundBuiltin()) == BuiltinFamily::Meta;
}

inline auto ShortTypeName(const Program& program, const Type& t) -> std::string
{
    if (t.m_Form == Type::Form::Named)
    {
        if (const auto k_St = program.m_Structures->find(t.m_Name); k_St != program.m_Structures->end())
        {
            return k_St->second->m_Name;
        }
        if (const auto k_En = program.m_Enumerations->find(t.m_Name); k_En != program.m_Enumerations->end())
        {
            return k_En->second->m_Name;
        }
    }
    return DisplayType(t);
}

// L-7 slice 4: a float travels as its f64 bit pattern; f32 results round through float
// after each operation (exact for + - * / from double, so it matches f32 hardware).
inline auto Encode(double v, const Type& t) -> Wide
{
    if (t.Bits() == 32)
    {
        v = static_cast<double>(static_cast<float>(v));
    }
    return Wide(std::bit_cast<uint64_t>(v));
}

struct Failure
{
    std::string m_Why;
    Span m_At;
    Failure(std::string reason, Span where) : m_Why(std::move(reason)), m_At(where)
    {
    }
};

enum class Flow
{
    Normal,
    Break,
    Continue,
    Return
};

struct PlaceStep
{
    size_t m_Index = 0;
    bool m_IsIndex = false;
    Span m_Span{};
};

struct PlacePath
{
    int m_Symbol = -1;
    std::vector<PlaceStep> m_Steps;
};

struct Machine
{
    const ConstEval::Resolve& m_Resolve;
    uint64_t m_Steps = 0;
    int m_Depth = 0;
    std::unordered_map<int, ConstEval::Value>* m_Locals = nullptr;
    const PlacePath* m_PlacePath = nullptr; // `x op= v`: stable place path resolved when PlaceValue runs
    ConstEval::Value m_Returned{};
    // L-7 slice 6: the generic const fn running now (nullptr = none) and its type arguments.
    const ConstEval::Generics* m_Generics = nullptr;
    const Function* m_InstanceOf = nullptr;
    std::vector<Type> m_InstanceArgs{};
    struct MetaScope
    {
        enum class Kind
        {
            StructField,
            Variant,
            VariantField,
            Method
        };
        Kind m_Kind = Kind::StructField;
        int m_Symbol = 0;
        std::string m_ParamName;
        Type m_TargetType;
        Type m_FieldType;
        size_t m_Index = 0;
        const Structure* m_Structure = nullptr;
        const Enumeration* m_Enumeration = nullptr;
        size_t m_VariantIndex = 0;
        const Function* m_Method = nullptr;
        std::string m_MethodShortName;
        GenericParam m_BoundParam{};
    };
    std::vector<MetaScope> m_MetaScopes{};
    std::optional<std::string> m_SiteModuleOverride{};
    std::unordered_map<const Function*, std::string> m_FnSiteModules{};
    std::optional<Failure> m_Failure{};

    struct ScopeGuard
    {
        Machine& m_Machine;
        std::unordered_map<int, ConstEval::Value>* m_Locals;
        const PlacePath* m_PlacePath;
        std::vector<MetaScope> m_MetaScopes;
        const Function* m_InstanceOf;
        std::vector<Type> m_InstanceArgs;
        std::optional<std::string> m_SiteModuleOverride;
        ScopeGuard(Machine& machine, std::unordered_map<int, ConstEval::Value>* locals, const PlacePath* placePath,
                   std::vector<MetaScope> metaScopes, const Function* instanceOf, std::vector<Type> instanceArgs,
                   std::optional<std::string> siteModuleOverride)
            : m_Machine(machine), m_Locals(locals), m_PlacePath(placePath), m_MetaScopes(std::move(metaScopes)),
              m_InstanceOf(instanceOf), m_InstanceArgs(std::move(instanceArgs)),
              m_SiteModuleOverride(std::move(siteModuleOverride))
        {
        }
        ScopeGuard(const ScopeGuard&) = delete;
        auto operator=(const ScopeGuard&) -> ScopeGuard& = delete;
        ScopeGuard(ScopeGuard&&) = delete;
        auto operator=(ScopeGuard&&) -> ScopeGuard& = delete;
        ~ScopeGuard()
        {
            m_Machine.m_Locals = m_Locals;
            m_Machine.m_PlacePath = m_PlacePath;
            m_Machine.m_MetaScopes = std::move(m_MetaScopes);
            m_Machine.m_InstanceOf = m_InstanceOf;
            m_Machine.m_InstanceArgs = std::move(m_InstanceArgs);
            m_Machine.m_SiteModuleOverride = std::move(m_SiteModuleOverride);
            --m_Machine.m_Depth;
        }
    };

    [[nodiscard]]
    auto SiteModule() const -> const std::string&;
    [[nodiscard]]
    auto FindMetaScope(int sym) const -> const MetaScope*;
    [[nodiscard]]
    auto SubstituteMeta(const Type& t) const -> Type;
    [[nodiscard]]
    auto Concrete(const Type& t) const -> Type;

    [[nodiscard]]
    auto Failed() const noexcept -> bool
    {
        return m_Failure.has_value();
    }
    void Fail(std::string why, Span at);
    auto Charge(uint64_t n, Span at) -> bool;
    auto Tick(Span at) -> bool;
    static auto Cells(const ConstEval::Value& v) -> uint64_t;
    auto Copied(const ConstEval::Value& v, Span at) -> Value;
    auto ZeroValue(const Type& t, Span at) -> Value;
    auto Checked(Wide v, const Type& t, const std::string& op, Span at) -> Wide;
    auto Binary(const Expr& e) -> Wide;
    auto FloatBinary(const Expr& e, double a, double b) -> Wide;
    auto EvalWideValue(const Expr& e) -> Wide;
    auto CapturePlace(const Expr& e) -> std::optional<PlacePath>;
    auto ResolvePlace(const PlacePath& path) -> Value*;
    auto Place(const Expr& e) -> Value*;
    auto Part(ConstEval::Value& base, const Expr& e) -> Value*;
    auto Aggregate(const Expr& e) -> Value;
    auto Eval(const Expr& e) -> Value;
    auto AnnotationLookup(const std::vector<UserAnnotation>* list, const Type& ann, bool hasOnly) -> Value;
    auto MetaCall(const Expr& e) -> Value;
    auto Select(const Expr& e) -> const MatchArm*;
    auto Invoke(const Function& f, std::vector<Value> args, Span at, std::vector<Type> typeArgs = {}) -> Value;
    auto Statements(const std::vector<S>& list) -> Flow;
    auto ConstForStatement(const Stmt& st) -> Flow;
    auto Statement(const Stmt& st) -> Flow;
};

} // namespace Agni::ConstEval::Internal
