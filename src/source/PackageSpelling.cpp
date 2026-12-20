#include "source/PackageSpelling.hpp"

#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace Agni
{

namespace
{
// D237: identity -> spelling. A request or analysis binds the spellings of its
// own plan (PackageSpellingScope): which package is the entry depends on the
// open document, so one process-wide last-writer map spelled a document's types
// by another document's plan. The process default (register_package_names)
// serves the CLI, which holds exactly one plan.
struct DefaultSpellings
{
    std::mutex m_Lock;
    std::shared_ptr<const PackageSpellings> m_Spellings;
};
auto DefaultSpellings() -> DefaultSpellings&
{
    static struct DefaultSpellings names;
    return names;
}
auto BoundSpellings() -> std::shared_ptr<const PackageSpellings>&
{
    thread_local std::shared_ptr<const PackageSpellings> bound;
    return bound;
}
auto ActiveSpellings() -> std::shared_ptr<const PackageSpellings>
{
    if (const auto& bound = BoundSpellings())
    {
        return bound;
    }
    auto& names = DefaultSpellings();
    const std::lock_guard k_Guard(names.m_Lock);
    return names.m_Spellings;
}
auto NameChar(char c) -> bool
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}
// The package spelling for the identity that `text` starts with at `at` (a
// whole identifier), and its end; nullopt when none.
auto RegisteredIdentity(const PackageSpellings* spellings, std::string_view text, size_t at)
    -> std::optional<std::pair<PackageSpelling, size_t>>
{
    if (!spellings || text.compare(at, 2, "p_") != 0 || (at > 0 && NameChar(text[at - 1])))
    {
        return std::nullopt;
    }
    auto end = at + 2;
    while (end < text.size() && NameChar(text[end]))
    {
        ++end;
    }
    const auto k_Found = spellings->find(text.substr(at, end - at));
    if (k_Found == spellings->end())
    {
        return std::nullopt;
    }
    return std::pair{k_Found->second, end};
}
} // namespace
auto PackageSpellingsBound() -> bool
{
    return BoundSpellings() != nullptr;
}

void SetDefaultPackageSpellings(std::shared_ptr<const PackageSpellings> spellings)
{
    auto& names = DefaultSpellings();
    const std::lock_guard k_Guard(names.m_Lock);
    names.m_Spellings = std::move(spellings);
}
void ClearPackageNames()
{
    auto& names = DefaultSpellings();
    const std::lock_guard k_Guard(names.m_Lock);
    names.m_Spellings.reset();
    BoundSpellings().reset();
}
void SetPackageSpellings(std::shared_ptr<const PackageSpellings> spellings)
{
    BoundSpellings() = std::move(spellings);
}
PackageSpellingScope::PackageSpellingScope(std::shared_ptr<const PackageSpellings> spellings)
    : m_Previous(BoundSpellings())
{
    BoundSpellings() = std::move(spellings);
}
PackageSpellingScope::~PackageSpellingScope()
{
    BoundSpellings() = std::move(m_Previous);
}
auto UserText(std::string_view text) -> std::string
{
    const auto k_Spellings = ActiveSpellings();
    std::string result;
    size_t copied = 0;
    for (auto at = text.find("p_"); at != std::string_view::npos; at = text.find("p_", at + 1))
    {
        const auto k_Found = RegisteredIdentity(k_Spellings.get(), text, at);
        if (!k_Found)
        {
            continue;
        }
        const auto& [k_Spelling, k_End] = *k_Found;
        result.append(text.substr(copied, at - copied));
        const bool k_Colons = text.compare(k_End, 2, "::") == 0;
        const bool k_Dotted = k_Colons || (k_End < text.size() && text[k_End] == '.');
        if (!(k_Spelling.m_Entry && k_Dotted))
        {
            result += k_Spelling.m_Label;
            result += k_Dotted ? "::" : "";
        }
        copied = k_Dotted ? k_End + (k_Colons ? 2 : 1) : k_End;
        at = copied - 1;
    }
    if (copied == 0)
    {
        return std::string(text);
    }
    result.append(text.substr(copied));
    return result;
}
auto DisplayName(std::string_view internal) -> std::string
{
    const auto k_Spellings = ActiveSpellings();
    std::string result;
    size_t at = 0;
    if (const auto k_Found = RegisteredIdentity(k_Spellings.get(), internal, 0))
    {
        const auto& [k_Spelling, k_End] = *k_Found;
        const bool k_Dotted = k_End < internal.size() && internal[k_End] == '.';
        if (!(k_Spelling.m_Entry && k_Dotted))
        {
            result = k_Spelling.m_Label;
            result += k_Dotted ? "::" : "";
        }
        at = k_Dotted ? k_End + 1 : k_End;
    }
    for (; at < internal.size(); ++at)
    {
        // Parametric instance keys contain declaration identities (see
        // append_parameter_key).
        if (internal[at] == '@' && internal.substr(at, 2) == "@{")
        {
            if (const auto k_End = internal.find('}', at + 2); k_End != std::string_view::npos)
            {
                at = k_End;
                continue;
            }
        }
        if (internal[at] == '.')
        {
            result += "::";
        }
        else
        {
            result += internal[at];
        }
    }
    return result;
}

} // namespace Agni
