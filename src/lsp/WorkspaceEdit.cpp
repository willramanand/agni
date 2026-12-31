#include "lsp/WorkspaceEdit.hpp"

#include <algorithm>
#include <charconv>
#include <unordered_map>
#include <utility>

#include "analysis/ResolutionIndex.hpp"
#include "base/Cancellation.hpp"
#include "base/Hash.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/BodySummaries.hpp"
#include "model/Interface.hpp"
#include "model/Unit.hpp"

namespace Agni::Lsp
{
auto DescribeBodies(const Unit& unit) -> BodyLayout
{
    if (!unit.m_Source->m_Diagnostics.empty())
    {
        return {};
    }
    BodyLayout layout;
    const std::string_view k_Text(unit.m_Source->m_Text);
    layout.m_Size = k_Text.size();
    // A closure materializes a declaration inside its containing function.
    // Keep that entire body in the fingerprint, including captured names.
    std::vector<size_t> closures;
    for (const auto& fn : unit.m_Module.m_Functions)
    {
        if (fn.m_Closure)
        {
            closures.push_back(fn.m_Span.m_Start);
        }
    }
    std::sort(closures.begin(), closures.end());
    for (const auto& fn : unit.m_Module.m_Functions)
    {
        if (!fn.m_Test && !fn.m_Poisoned && !fn.m_PartialBody && fn.m_DestructorTarget.empty() &&
            SummaryPlainFunction(fn) && fn.m_Body->m_Kind == Stmt::Kind::Block)
        {
            const auto k_Body = fn.m_Body->m_Span;
            const auto k_At = std::lower_bound(closures.begin(), closures.end(), k_Body.m_Start);
            if (k_At == closures.end() || *k_At >= k_Body.m_End)
            {
                layout.m_Bodies.push_back(k_Body);
            }
        }
    }
    if (layout.m_Bodies.empty())
    {
        return {};
    }
    std::sort(layout.m_Bodies.begin(), layout.m_Bodies.end(),
              [](Span a, Span b)
              {
                  return a.m_Start < b.m_Start;
              });
    // Frame the unchanged slices individually. This includes all signatures,
    // imports, private declarations and everything outside eligible bodies.
    Hasher hash;
    hash.UpdateField(unit.m_PackageId);
    hash.UpdateField(unit.m_Module.m_Name);
    hash.UpdateField(InterfaceText(unit.m_Module));
    size_t start = 0;
    for (const auto k_Body : layout.m_Bodies)
    {
        if (k_Body.m_Start < start || k_Body.m_Start >= k_Body.m_End || k_Body.m_End > k_Text.size() ||
            k_Text[k_Body.m_Start] != '{' || k_Text[k_Body.m_End - 1] != '}')
        {
            return {};
        }
        hash.UpdateField(k_Text.substr(start, k_Body.m_Start - start));
        start = k_Body.m_End;
    }
    hash.UpdateField(k_Text.substr(start));
    layout.m_Shape = hash.GetHexDigest();
    return layout;
}

auto WorkspaceEdit::Translate(size_t& offset) const -> bool
{
    const auto& bodies = m_Old.m_Bodies;
    const auto k_After = std::partition_point(bodies.begin(), bodies.end(),
                                              [offset](Span body)
                                              {
                                                  return body.m_Start < offset;
                                              });
    if (k_After == bodies.begin())
    {
        return true;
    }
    const auto k_Last = static_cast<size_t>(k_After - bodies.begin() - 1);
    if (offset < bodies[k_Last].m_End)
    {
        return false; // an address inside a replaced body has no translation
    }
    offset = m_New.m_Bodies[k_Last].m_End + (offset - bodies[k_Last].m_End);
    return offset <= m_New.m_Size;
}

auto WorkspaceEdit::Apply(WorkspaceIndex& index) const -> bool
{
    const auto k_File = std::find_if(index.m_Files.begin(), index.m_Files.end(),
                                     [&](const auto& file)
                                     {
                                         return file.m_Key == m_Key;
                                     });
    if (k_File == index.m_Files.end() || m_New.m_Bodies.size() != m_Old.m_Bodies.size() || m_Old.m_Shape.empty() ||
        m_Old.m_Shape != m_New.m_Shape)
    {
        return false;
    }
    const auto k_Id = static_cast<uint32_t>(k_File - index.m_Files.begin());
    // Move incoming uses by declaration, including declarations following a
    // growing or shrinking body. Module names are targets too, even though
    // they are not listed in workspace/symbol.
    for (auto& symbol : index.m_Symbols)
    {
        if (symbol.m_File != k_Id)
        {
            continue;
        }
        if (!Translate(symbol.m_Span.m_Start) || !Translate(symbol.m_Span.m_End) ||
            !Translate(symbol.m_Extent.m_Start) || !Translate(symbol.m_Extent.m_End))
        {
            return false;
        }
    }
    const auto k_Prefix = m_Key + '#';
    decltype(index.m_References) incoming;
    for (auto at = index.m_References.begin(); at != index.m_References.end();)
    {
        if (PollCancellationNonThrowing())
        {
            RecordThreadCancelled();
            return false;
        }
        auto& sites = at->second;
        std::erase_if(sites,
                      [k_Id](const auto& site)
                      {
                          return site.m_File == k_Id;
                      });
        if (sites.empty())
        {
            at = index.m_References.erase(at);
        }
        else if (at->first.starts_with(k_Prefix))
        {
            Span target;
            const auto* begin = at->first.data() + k_Prefix.size();
            const auto* end = at->first.data() + at->first.size();
            const auto [k_Dash, k_First] = std::from_chars(begin, end, target.m_Start);
            if (k_First != std::errc{} || k_Dash == end || *k_Dash != '-')
            {
                return false;
            }
            const auto [k_Rest, k_Second] = std::from_chars(k_Dash + 1, end, target.m_End);
            if (k_Second != std::errc{} || k_Rest != end || target.m_Start >= target.m_End ||
                target.m_End > m_Old.m_Size || !Translate(target.m_Start) || !Translate(target.m_End))
            {
                return false;
            }
            incoming.emplace(DeclarationIdentity(m_Key, target), std::move(sites));
            at = index.m_References.erase(at);
        }
        else
        {
            ++at;
        }
    }
    index.m_References.merge(incoming);
    // Replace the whole file, including locals and links to other files,
    // with the current document checker's resolutions.
    std::unordered_map<std::string, std::string> keys;
    keys.emplace(m_Live->m_Source->m_Path, m_Key);
    for (const auto& ref : m_Live->m_Index.m_References)
    {
        if (PollCancellationNonThrowing())
        {
            RecordThreadCancelled();
            return false;
        }
        if (ref.m_File != m_Live->m_Source->m_Path || ref.m_Target.empty() ||
            ref.m_Declaration.m_End <= ref.m_Declaration.m_Start)
        {
            continue;
        }
        auto [at, added] = keys.try_emplace(ref.m_Target);
        if (added)
        {
            at->second = PathKey(Fs::path(ref.m_Target));
        }
        const bool k_Declaration = at->second == m_Key && ref.m_Span.m_Start == ref.m_Declaration.m_Start &&
                                   ref.m_Span.m_End == ref.m_Declaration.m_End;
        index.m_References[DeclarationIdentity(at->second, ref.m_Declaration)].push_back(
            {k_Id, ref.m_Span, k_Declaration});
    }
    ++index.m_Patched;
    return true;
}
} // namespace Agni::Lsp
