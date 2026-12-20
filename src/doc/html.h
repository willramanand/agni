#ifndef AGNI_SRC_DOC_HTML_H_
#define AGNI_SRC_DOC_HTML_H_

// Static API doc site from the doc JSON (docs/history.md#crux-doc "HTML site",
// step 6): `index.html` (package doc + module list), `m/<module>.html` (module
// doc, summary tables, free items with anchors), `t/<module>.<Type>.html` (type
// doc, member tables + details), `src/<file>.html` (escaped source with `#L<n>`
// anchors). Bodies render through render_markdown; `{@link}` becomes `<a>` to
// the resolved id's page. Offline: one inline stylesheet, no scripts.
#include "doc/source_texts.h"

#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace crux::doc {

struct SitePage {
  std::string path;  // relative to the site root, `/`-separated
  std::string html;
};

struct Site {
  std::vector<SitePage> pages;
  std::optional<std::string> error;  // malformed doc JSON
};

Site render_site(std::string_view doc_json, const SourceTexts& sources);

// Heading ids in one rendered body (`<hN id="...">`): an id in `items` (the
// page's item anchors) becomes `doc-<id>`, an id `used` already holds (an
// earlier body on the same page) takes `-2`,
// `-3`, ... (D350). Adds the final ids to `used`; the caller owns `used` per
// page (D352).
std::string dedupe_heading_ids(std::string html,
                               const std::set<std::string, std::less<>>& items,
                               std::set<std::string, std::less<>>& used);

// Module id `a::b` -> page stem `a.b` (D323).
std::string module_stem(std::string_view module_id);

}  // namespace crux::doc

#endif  // AGNI_SRC_DOC_HTML_H_
