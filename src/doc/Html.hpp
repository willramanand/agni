#pragma once

// Static API doc site from the doc JSON (docs/history.md#crux-doc "HTML site",
// step 6): `index.html` (package doc + module list), `m/<module>.html` (module
// doc, summary tables, free items with anchors), `t/<module>.<Type>.html` (type
// doc, member tables + details), `src/<file>.html` (escaped source with `#L<n>`
// anchors). Bodies render through render_markdown; `{@link}` becomes `<a>` to
// the resolved id's page. Offline: one inline stylesheet, no scripts.
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "doc/SourceTexts.hpp"

namespace Agni::Doc
{

struct SitePage
{
    std::string m_Path; // relative to the site root, `/`-separated
    std::string m_Html;
};

struct Site
{
    std::vector<SitePage> m_Pages;
    std::optional<std::string> m_Error; // malformed doc JSON
};

auto RenderSite(std::string_view docJson, const SourceTexts& sources) -> Site;

// Heading ids in one rendered body (`<hN id="...">`): an id in `items` (the
// page's item anchors) becomes `doc-<id>`, an id `used` already holds (an
// earlier body on the same page) takes `-2`,
// `-3`, ... (D350). Adds the final ids to `used`; the caller owns `used` per
// page (D352).
auto DedupeHeadingIds(std::string html, const std::set<std::string, std::less<>>& items,
                      std::set<std::string, std::less<>>& used) -> std::string;

// Module id `a::b` -> page stem `a.b` (D323).
auto ModuleStem(std::string_view moduleId) -> std::string;

} // namespace Agni::Doc
