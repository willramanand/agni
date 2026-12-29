#pragma once

#include <optional>

#include "model/Type.hpp"

namespace Agni
{

struct ExpectedType
{
    const Type* m_Ptr = nullptr;
    constexpr ExpectedType() noexcept : m_Ptr(nullptr)
    {
    }
    // NOLINTNEXTLINE(google-explicit-constructor) -- Intentional implicit ExpectedType adapter conversion.
    constexpr ExpectedType(std::nullopt_t) noexcept : m_Ptr(nullptr)
    {
    }
    // NOLINTNEXTLINE(google-explicit-constructor) -- Intentional implicit ExpectedType adapter conversion.
    constexpr ExpectedType(const Type* p) noexcept : m_Ptr(p)
    {
    }
    // NOLINTNEXTLINE(google-explicit-constructor) -- Intentional implicit ExpectedType adapter conversion.
    constexpr ExpectedType(const Type& t) noexcept : m_Ptr(&t)
    {
    }
    // NOLINTNEXTLINE(google-explicit-constructor) -- Intentional implicit ExpectedType adapter conversion.
    ExpectedType(const std::optional<Type>& o) noexcept : m_Ptr(o ? &*o : nullptr)
    {
    }
    // NOLINTNEXTLINE(google-explicit-constructor) -- Intentional implicit ExpectedType adapter conversion.
    ExpectedType(const OptionalType& o) noexcept : m_Ptr(o ? &*o : nullptr)
    {
    }
    constexpr explicit operator bool() const noexcept
    {
        return m_Ptr != nullptr;
    }
    [[nodiscard]]
    constexpr auto HasValue() const noexcept -> bool
    {
        return m_Ptr != nullptr;
    }
    constexpr auto operator*() const noexcept -> const Type&
    {
        return *m_Ptr;
    }
    constexpr auto operator->() const noexcept -> const Type*
    {
        return m_Ptr;
    }
    [[nodiscard]]
    auto ValueOr(const Type& fallback) const noexcept -> Type
    {
        return m_Ptr ? *m_Ptr : fallback;
    }
    // NOLINTNEXTLINE(google-explicit-constructor) -- Matches OptionalType implicit conversion to std::optional<Type>.
    operator std::optional<Type>() const
    {
        return m_Ptr ? std::optional<Type>(*m_Ptr) : std::nullopt;
    }
};

// Pure expected-type projection helpers (Edition 3 §5.8).
[[nodiscard]]
inline auto PeelOptionalExpected(ExpectedType expected) noexcept -> ExpectedType
{
    if (expected && expected->m_Form == Type::Form::Optional && expected->m_Element)
    {
        return ExpectedType{expected->m_Element.get()};
    }
    return {};
}

[[nodiscard]]
inline auto ElementExpected(ExpectedType expected) noexcept -> ExpectedType
{
    if (!expected)
    {
        return {};
    }
    if ((expected->m_Form == Type::Form::Array || expected->m_Form == Type::Form::Result) && expected->m_Element)
    {
        return ExpectedType{expected->m_Element.get()};
    }
    if (expected->Reference() && expected->m_Element && expected->m_Element->m_Form == Type::Form::Array &&
        expected->m_Element->m_Element)
    {
        return ExpectedType{expected->m_Element->m_Element.get()};
    }
    return {};
}

[[nodiscard]]
inline auto ErrorExpected(ExpectedType expected) noexcept -> ExpectedType
{
    if (expected && expected->m_Form == Type::Form::Result && expected->m_Error)
    {
        return ExpectedType{expected->m_Error.get()};
    }
    return {};
}

// Edition 3 (§5.8): internal expected-type projection markers for `try` and `await`.
// Never escape into diagnostics, AST types, or type unification bindings.
[[nodiscard]]
inline auto IsAnyErrorType(const Type& t) noexcept -> bool
{
    return t.m_Form == Type::Form::Named && t.m_Name == "$any_err";
}

[[nodiscard]]
inline auto IsTryOptionalType(const Type& t) noexcept -> bool
{
    return t.m_Form == Type::Form::Named && t.m_Name == "$try_opt";
}

[[nodiscard]]
inline auto IsAwaitOutputType(const Type& t) noexcept -> bool
{
    return t.m_Form == Type::Form::Named && t.m_Name == "$await_out";
}

[[nodiscard]]
inline auto IsProjectedExpected(const Type& t) noexcept -> bool
{
    return t.m_Form == Type::Form::Result && t.m_Error &&
           (IsAnyErrorType(*t.m_Error) || IsTryOptionalType(*t.m_Error) || IsAwaitOutputType(*t.m_Error));
}

[[nodiscard]]
inline auto MakeTryExpected(const Type& okType) -> Type
{
    return Type::Result(okType, Type{"$any_err"});
}

[[nodiscard]]
inline auto MakeTryOptionalExpected(const Type& payloadType) -> Type
{
    return Type::Result(payloadType, Type{"$try_opt"});
}

[[nodiscard]]
inline auto MakeAwaitExpected(const Type& outType) -> Type
{
    return IsProjectedExpected(outType) ? outType : Type::Result(outType, Type{"$await_out"});
}

[[nodiscard]]
inline auto PeelProjectedExpected(const Type& t) noexcept -> const Type&
{
    const Type* cur = &t;
    while (IsProjectedExpected(*cur) && cur->m_Element)
    {
        cur = cur->m_Element.get();
    }
    return *cur;
}

[[nodiscard]]
inline auto PeelAwaitExpected(const Type& t) -> Type
{
    if (t.m_Form == Type::Form::Result && t.m_Error && IsAwaitOutputType(*t.m_Error) && t.m_Element)
    {
        return *t.m_Element;
    }
    return t;
}

} // namespace Agni
