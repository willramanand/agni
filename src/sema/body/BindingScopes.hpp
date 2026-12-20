#pragma once

#include <cstddef>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/StringHash.hpp"
#include "model/Type.hpp"
#include "model/WideConstant.hpp"

namespace Agni
{

struct Constant;
struct Binding
{
    Type m_Type;
    int m_Id = 0;
    bool m_Mut = false;
    WideConstant m_Constant;
    std::optional<double> m_FloatingConstant = {};
    std::string m_LinkName;
    bool m_Poisoned = false;
    bool m_Foreign = false;           // R6a.7 slice 4: an `extern C let / var` (link_name =
                                      // the C symbol)
    const Constant* m_View = nullptr; // RF1.c (D1029): a static view constant (uses = its literal)
    // PF1.c (P-007): a composite constant (array / struct literal); each use = a
    // copy of it.
    const Constant* m_Composite = nullptr;
};

// Keep inactive maps empty for reuse. The first scope always belongs to the
// module, even when a lifted expression is being checked.
class BindingScopes
{
    std::vector<StringUnorderedMap<Binding>> m_Pool{1};
    size_t m_Active = 1;

public:
    [[nodiscard]]
    auto Size() const noexcept -> size_t
    {
        return m_Active;
    }
    auto ModuleScope() noexcept -> StringUnorderedMap<Binding>&
    {
        return m_Pool[0];
    }
    [[nodiscard]]
    auto ModuleScope() const noexcept -> const StringUnorderedMap<Binding>&
    {
        return m_Pool[0];
    }
    auto Current() noexcept -> StringUnorderedMap<Binding>&
    {
        return m_Pool[m_Active - 1];
    }
    [[nodiscard]]
    auto Current() const noexcept -> const StringUnorderedMap<Binding>&
    {
        return m_Pool[m_Active - 1];
    }
    auto operator[](size_t i) noexcept -> StringUnorderedMap<Binding>&
    {
        return m_Pool[i];
    }
    auto operator[](size_t i) const noexcept -> const StringUnorderedMap<Binding>&
    {
        return m_Pool[i];
    }
    void Push()
    {
        if (m_Active == m_Pool.size())
        {
            m_Pool.emplace_back();
        }
        ++m_Active;
    }
    void Pop()
    {
        --m_Active;
        if (!m_Pool[m_Active].empty())
        {
            m_Pool[m_Active].clear();
        }
    }
    auto ReverseBegin() noexcept
    {
        return std::make_reverse_iterator(m_Pool.begin() + static_cast<std::ptrdiff_t>(m_Active));
    }
    auto ReverseEnd() noexcept
    {
        return m_Pool.rend();
    }
    [[nodiscard]]
    auto ReverseBegin() const noexcept
    {
        return std::make_reverse_iterator(m_Pool.cbegin() + static_cast<std::ptrdiff_t>(m_Active));
    }
    [[nodiscard]]
    auto ReverseEnd() const noexcept
    {
        return m_Pool.crend();
    }
    [[nodiscard]]
    auto HasLocalRoot(std::string_view name) const -> bool
    {
        const auto k_Root = name.substr(0, name.find('.'));
        for (auto scope = ReverseBegin(); scope != ReverseEnd(); ++scope)
        {
            if (!scope->empty() && scope->contains(k_Root))
            {
                return true;
            }
        }
        return false;
    }
};

} // namespace Agni
