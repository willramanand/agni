#pragma once

namespace Agni
{

// Suppress duplicate warnings while substituting a declaration. The current
// owner is restored when nested signature resolution exits.
class DeprecatedSuppressGuard
{
public:
    static auto Suppressed() -> bool
    {
        return s_Depth > 0;
    }
    explicit DeprecatedSuppressGuard(bool enable = true) noexcept : m_Active(enable)
    {
        if (m_Active)
        {
            ++s_Depth;
        }
    }
    DeprecatedSuppressGuard(const DeprecatedSuppressGuard&) = delete;
    auto operator=(const DeprecatedSuppressGuard&) -> DeprecatedSuppressGuard& = delete;
    ~DeprecatedSuppressGuard()
    {
        if (m_Active)
        {
            --s_Depth;
        }
    }

private:
    inline static thread_local int s_Depth = 0;
    bool m_Active;
};

class DeprecatedOwnerGuard
{
public:
    static auto Owner() -> const void*
    {
        return s_Current;
    }
    explicit DeprecatedOwnerGuard(const void* owner) noexcept : m_Prev(s_Current)
    {
        if (owner)
        {
            s_Current = owner;
        }
    }
    DeprecatedOwnerGuard(const DeprecatedOwnerGuard&) = delete;
    auto operator=(const DeprecatedOwnerGuard&) -> DeprecatedOwnerGuard& = delete;
    ~DeprecatedOwnerGuard()
    {
        s_Current = m_Prev;
    }

private:
    inline static thread_local const void* s_Current = nullptr;
    const void* m_Prev;
};

} // namespace Agni
