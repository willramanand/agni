#include "syntax/Annotations.hpp"

#include <cstdio>
#include <cstdlib>
#include <string_view>

void CheckBuiltinAnnotations()
{
    namespace Annotations = Agni::Annotations;
    const auto k_Entries = Annotations::Entries();
    if (k_Entries.empty() || !Annotations::Find("layout", "align") || Annotations::Find("layout", "not_a_directive") ||
        !Annotations::ReservedNamespace("target") || Annotations::ReservedNamespace("project"))
    {
        std::fputs("built-in annotation ownership changed\n", stderr);
        std::exit(1);
    }
    for (const auto& entry : k_Entries)
    {
        if (Annotations::Find(entry.m_Space, entry.m_Name) != &entry)
        {
            std::fputs("ambiguous built-in annotation entry\n", stderr);
            std::exit(1);
        }
    }
    constexpr std::string_view k_Head = R"(/* note */ @deprecated(since = "1", note = "use new") fn old() {})";
    Annotations::DeprecationInfo info;
    if (!Annotations::ParseLeadingDeprecation(k_Head, 0, k_Head.size(), info) ||
        Annotations::FormatDeprecationMessage("old", info) != "'old' is deprecated (since 1): use new")
    {
        std::fputs("deprecation spelling or source range changed\n", stderr);
        std::exit(1);
    }
}
