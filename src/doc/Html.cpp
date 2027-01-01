// Static API doc site (docs/history.md#crux-doc "HTML site", step 6;
// D323-D326).

#include "doc/Html.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "doc/Editor.hpp"
#include "doc/markdown/Markdown.hpp"
#include "doc/SourceTexts.hpp"
#include "protocol/Json.hpp"
#include "support/json_escape/JsonEscape.hpp"

namespace Agni::Doc
{
namespace
{

using Agni::Protocol::Json;

// Light / dark tokens shared with the manual site (scripts/build_manual.py
// STYLE).
constexpr std::string_view k_Style = R"css(
:root { color-scheme: light dark; --bg:#fbfbf9; --fg:#1d1f21; --muted:#5b6168; --line:#d9dcdf;
  --accent:#1f5fbf; --code-bg:#f1f2f0; --badge-bg:#dfe9f8; --badge-fg:#17407f; --warn-bg:#f8e7d0;
  --warn-fg:#7a4300; }
@media (prefers-color-scheme: dark) { :root { --bg:#16181b; --fg:#e2e4e6; --muted:#9aa1a8;
  --line:#33373c; --accent:#7fb0ff; --code-bg:#22252a; --badge-bg:#203350; --badge-fg:#c4d9ff;
  --warn-bg:#4a3215; --warn-fg:#ffd8a8; } }
* { box-sizing:border-box; }
body { margin:0; background:var(--bg); color:var(--fg); font:16px/1.55 system-ui, sans-serif; }
header { border-bottom:1px solid var(--line); padding:.6rem 16px; font-size:.95rem; }
main { max-width:60rem; margin:0 auto; padding:1rem 16px 3rem; }
a { color:var(--accent); }
code, pre { font-family:ui-monospace, Consolas, monospace; font-size:.92em; }
code { background:var(--code-bg); padding:.05em .3em; border-radius:3px; }
pre { background:var(--code-bg); padding:.7rem .9rem; overflow-x:auto; border-radius:4px; }
pre code { background:none; padding:0; }
table { border-collapse:collapse; width:100%; margin:.5rem 0 1.2rem; }
td, th { border-bottom:1px solid var(--line); padding:.3rem .5rem; text-align:left; vertical-align:top; }
.badge { display:inline-block; font-size:.75rem; padding:0 .45em; margin-left:.4em; border-radius:3px;
  background:var(--badge-bg); color:var(--badge-fg); vertical-align:middle; }
.badge.deprecated { background:var(--warn-bg); color:var(--warn-fg); }
.contract-card { display:flex; flex-wrap:wrap; gap:.35rem; align-items:center; margin:.35rem 0 .6rem;
  font-size:.82rem; }
.contract-label { color:var(--muted); font-weight:600; margin-right:.15rem; }
.contract-pill { display:inline-block; background:var(--code-bg); border:1px solid var(--line);
  border-radius:3px; padding:.05rem .45rem; font-family:ui-monospace, Consolas, monospace; }
.item { border-top:1px solid var(--line); margin-top:1.5rem; padding-top:.5rem; }
.sig { font-weight:600; }
.src-link { float:right; font-size:.85rem; }
.muted { color:var(--muted); }
.code .cap { font-size:.8rem; margin-bottom:-.3rem; }
.code pre { margin-top:.3rem; }
pre.source span { display:block; }
pre.source a.n { display:inline-block; width:3.5em; color:var(--muted); text-decoration:none; }
pre.source span:target { background:var(--badge-bg); }
header .all { margin-left:1rem; }
#agni-search { margin-left:1rem; padding:.15rem .4rem; font:inherit; background:var(--bg); color:var(--fg);
  border:1px solid var(--line); border-radius:3px; }
#agni-results { list-style:none; margin:.3rem 0 0; padding:0; max-width:60rem; }
#agni-results li { padding:.1rem 0; }
)css";

// Vanilla search over search-index.js (no deps): prefix matches first, then
// substring.
constexpr std::string_view k_SearchScript = R"js((function () {
  var me = document.currentScript, root = (me && me.getAttribute("data-root")) || "";
  var box = document.getElementById("agni-search"), list = document.getElementById("agni-results");
  var rows = window.AGNI_SEARCH;
  if (!box || !list || !rows) { return; }
  box.hidden = false;
  function show(query) {
    while (list.firstChild) { list.removeChild(list.firstChild); }
    query = query.trim().toLowerCase();
    if (!query) { return; }
    var prefix = [], inner = [];
    for (var i = 0; i < rows.length; i++) {
      var path = rows[i][0].toLowerCase(), name = path.split(/::|\./).pop();
      if (path.indexOf(query) === 0 || name.indexOf(query) === 0) { prefix.push(rows[i]); }
      else if (path.indexOf(query) >= 0) { inner.push(rows[i]); }
    }
    var hits = prefix.concat(inner).slice(0, 50);
    for (var j = 0; j < hits.length; j++) {
      var li = document.createElement("li"), a = document.createElement("a");
      var code = document.createElement("code"), kind = document.createElement("span");
      a.href = root + hits[j][3];
      code.textContent = hits[j][0];
      a.appendChild(code);
      kind.className = "muted";
      kind.textContent = " " + hits[j][1] + (hits[j][2] ? " - " + hits[j][2] : "");
      li.appendChild(a);
      li.appendChild(kind);
      list.appendChild(li);
    }
  }
  box.addEventListener("input", function () { show(box.value); });
  box.addEventListener("keydown", function (event) {
    var first = list.querySelector("a");
    if (event.key === "Enter" && first) { window.location.href = first.href; }
  });
})();
)js";

auto Escape(std::string_view text) -> std::string
{
    std::string out;
    for (const char k_C : text)
    {
        switch (k_C)
        {
        case '&':
            out += "&amp;";
            break;
        case '<':
            out += "&lt;";
            break;
        case '>':
            out += "&gt;";
            break;
        case '"':
            out += "&quot;";
            break;
        default:
            out += k_C;
        }
    }
    return out;
}

auto Str(const Json& value, std::string_view key) -> std::string
{
    const auto* text = value.StringAt(key);
    return text ? *text : std::string();
}

struct Tag
{
    std::string m_Name, m_Argument, m_Text;
};
struct Link
{
    std::string m_Path, m_Label, m_Target;
};
struct Block
{
    std::string m_Summary, m_Doc;
    std::vector<Tag> m_Tags;
    std::vector<Link> m_Links;
};
struct ContractInfo
{
    std::string m_Alloc, m_Panics, m_Blocks, m_Thread;
};
struct Item
{
    std::string m_Id, m_Kind, m_Name, m_Signature, m_File;
    std::string m_Visibility;
    std::vector<std::string> m_Targets;
    int64_t m_Line = 0;
    Block m_Block;
    std::optional<ContractInfo> m_Contract;
};
struct ModuleDoc
{
    std::string m_Path;
    Block m_Block;
    std::vector<Item> m_Items;
};

auto ReadBlock(const Json& value) -> Block
{
    Block block{Str(value, "summary"), Str(value, "doc"), {}, {}};
    if (const auto* tags = value.Get("tags"); tags && tags->IsArray())
    {
        for (const auto& tag : tags->Items())
        {
            block.m_Tags.push_back({Str(tag, "name"), Str(tag, "argument"), Str(tag, "text")});
        }
    }
    if (const auto* links = value.Get("links"); links && links->IsArray())
    {
        for (const auto& link : links->Items())
        {
            block.m_Links.push_back({Str(link, "path"), Str(link, "label"), Str(link, "target")});
        }
    }
    return block;
}

// `a/b.agni` -> a safe relative page path below `src/` (no `..`, no drive or
// root, plain bytes).
auto SourceStem(std::string_view file) -> std::string
{
    std::string out;
    std::string segment;
    const auto k_Flush = [&]
    {
        if (!segment.empty() && segment != "." && segment != "..")
        {
            out += (out.empty() ? "" : "/") + segment;
        }
        segment.clear();
    };
    for (const char k_C : file)
    {
        if (k_C == '/' || k_C == '\\')
        {
            k_Flush();
        }
        else
        {
            const auto k_Byte = static_cast<unsigned char>(k_C);
            segment += std::isalnum(k_Byte) || k_C == '.' || k_C == '-' || k_C == '_' ? k_C : '_';
        }
    }
    k_Flush();
    return out.empty() ? "source" : out;
}

auto Up(std::string_view page) -> std::string
{
    std::string out;
    for (const char k_C : page)
    {
        if (k_C == '/')
        {
            out += "../";
        }
    }
    return out;
}

// A Windows device name (`con`, `nul.x`, `COM1` ...): reserved there whatever
// the extension, so `con.html` is not a file. Checked per path segment,
// case-folded, on the part before the first
// `.`. Only called on stems `claim` already reduced to ASCII letters, digits,
// `.`, `-`, `_` (every other byte, so `$` and the UTF-8 bytes of `com¹`,
// becomes `_`): `conin$`, `conout$`, `clock$` and the superscript `com¹-³` /
// `lpt¹-³` can never reach it, so they need no entry here.
auto WindowsDevice(std::string_view segment) -> bool
{
    std::string base(segment.substr(0, segment.find('.')));
    for (auto& c : base)
    {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (base == "con" || base == "prn" || base == "aux" || base == "nul")
    {
        return true;
    }
    return base.size() == 4 && (base.starts_with("com") || base.starts_with("lpt")) && base[3] >= '1' && base[3] <= '9';
}

auto IsType(std::string_view kind) -> bool
{
    return kind == "struct" || kind == "enum" || kind == "interface";
}

auto MemberSeparator(std::string_view name) -> std::pair<size_t, size_t>
{
    if (const auto k_Dot = name.find('.'); k_Dot != std::string_view::npos)
    {
        return {k_Dot, 1};
    }
    if (const auto k_Colon = name.find("::"); k_Colon != std::string_view::npos)
    {
        return {k_Colon, 2};
    }
    return {std::string_view::npos, 0};
}

class Renderer
{
public:
    Renderer(std::string package, std::string version, std::vector<ModuleDoc> modules, const SourceTexts& sources)
        : m_Package(std::move(package)), m_Version(std::move(version)), m_Modules(std::move(modules)),
          m_Sources(sources)
    {
        // Page paths first (D327): stems are claimed case-folded, so `Foo` / `foo`
        // or `a b.agni` / `a_b.agni` never land on one file on a case-insensitive
        // file system.
        for (const auto& module : m_Modules)
        {
            m_Urls[module.m_Path] = Claim("m/", ModuleStem(module.m_Path));
            for (const auto& item : module.m_Items)
            {
                if (IsType(item.m_Kind) && MemberSeparator(item.m_Name).first == std::string_view::npos)
                {
                    m_Urls[item.m_Id] = Claim("t/", ModuleStem(module.m_Path) + "." + item.m_Name);
                }
            }
        }
        for (const auto& [k_File, k_Text] : m_Sources)
        {
            m_SourcePages[k_File] = Claim("src/", SourceStem(k_File));
        }
        // Anchors: free items claim `#name` first; a member takes `#member` unless
        // that is taken on its page (a field and a method of one type, an alias
        // method against a free item), then `#Owner.member`: no identifier-only
        // free anchor and no Markdown heading id holds a `.`, so the second form
        // cannot clash either.
        for (const auto& module : m_Modules)
        {
            const std::string k_ModuleUrl = m_Urls[module.m_Path];
            for (const auto& item : module.m_Items)
            {
                if (MemberSeparator(item.m_Name).first != std::string_view::npos)
                {
                    continue;
                }
                if (!IsType(item.m_Kind))
                { // types have their own page, claimed above
                    m_Anchors[k_ModuleUrl].insert(item.m_Name);
                    m_Urls[item.m_Id] = k_ModuleUrl + "#" + item.m_Name;
                }
                if (IsType(item.m_Kind) || item.m_Kind == "type")
                {
                    m_TypesByName[item.m_Name].push_back(item.m_Id);
                    m_TypeIds.insert(item.m_Id);
                }
            }
            for (const auto& item : module.m_Items)
            {
                const auto k_Sep = MemberSeparator(item.m_Name);
                if (k_Sep.first == std::string_view::npos)
                {
                    continue;
                }
                const std::string k_Owner = item.m_Name.substr(0, k_Sep.first);
                const Item* type = Find(module, k_Owner);
                const std::string k_PageUrl = type && IsType(type->m_Kind) ? TypePage(module, k_Owner) : k_ModuleUrl;
                auto& taken = m_Anchors[k_PageUrl];
                std::string anchor = item.m_Name.substr(k_Sep.first + k_Sep.second);
                if (!taken.insert(anchor).second)
                {
                    anchor = item.m_Name;
                    taken.insert(anchor);
                }
                std::string url = k_PageUrl;
                url += '#';
                url += anchor;
                m_Urls[item.m_Id] = std::move(url);
            }
        }
    }

    auto Run() -> std::vector<SitePage>
    {
        std::vector<SitePage> pages;
        pages.push_back({"index.html", Index()});
        pages.push_back({"all.html", AllPage()});
        pages.push_back({"search-index.js", SearchIndex()});
        pages.push_back({"search.js", std::string(k_SearchScript)});
        for (const auto& module : m_Modules)
        {
            pages.push_back({m_Urls[module.m_Path], ModulePage(module)});
            for (const auto& item : module.m_Items)
            {
                if (IsType(item.m_Kind))
                {
                    const auto k_Page = TypePage(module, item.m_Name);
                    pages.push_back({k_Page, TypePageHtml(module, item, k_Page)});
                }
            }
        }
        for (const auto& [k_File, k_Text] : m_Sources)
        {
            if (m_UsedFiles.contains(k_File))
            {
                const auto& page = m_SourcePages.at(k_File);
                pages.push_back({page, SourcePage(k_File, k_Text, page)});
            }
        }
        return pages;
    }

private:
    std::string m_Package, m_Version;
    std::vector<ModuleDoc> m_Modules;
    const SourceTexts& m_Sources;
    std::map<std::string, std::string, std::less<>> m_Urls;
    std::map<std::string, std::vector<std::string>, std::less<>> m_TypesByName;
    std::set<std::string, std::less<>> m_TypeIds;
    std::map<std::string, bool, std::less<>> m_UsedFiles;
    std::map<std::string, std::string, std::less<>> m_SourcePages;                    // file -> page path
    std::set<std::string, std::less<>> m_Taken;                                       // case-folded page paths
    std::set<std::string, std::less<>> m_TakenDirs;                                   // case-folded directory paths
    std::map<std::string, std::set<std::string, std::less<>>, std::less<>> m_Anchors; // page -> ids
    // Page -> heading ids earlier bodies on it took (D350); reset per page render
    // (D352).
    mutable std::map<std::string, std::set<std::string, std::less<>>, std::less<>> m_Headings;

    // `dir + stem + ".html"`, with `-2`, `-3`, ... when the case-folded path is
    // taken.
    auto Claim(std::string_view dir, const std::string& stem) -> std::string
    {
        const auto k_Fold = [](std::string text)
        {
            for (auto& c : text)
            {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            return text;
        };
        // Stems come from JSON names: plain bytes only, `/` only in source stems
        // (already safe), so a crafted module / type name can never leave DIR
        // (`..`, `\`, `:`, drive letters).
        std::string safe;
        for (const char k_C : stem)
        {
            const auto k_Byte = static_cast<unsigned char>(k_C);
            const bool k_Keep =
                std::isalnum(k_Byte) || k_C == '.' || k_C == '-' || k_C == '_' || (k_C == '/' && dir == "src/");
            safe += k_Keep ? k_C : '_';
        }
        if (safe.empty() || safe.front() == '.')
        {
            safe.insert(safe.begin(), '_');
        }
        // `con` -> `_con` (each segment of a source stem too: `src/nul/x.agni`)
        for (size_t start = 0; start <= safe.size();)
        {
            size_t end = safe.find('/', start);
            end = end == std::string::npos ? safe.size() : end;
            if (WindowsDevice(std::string_view(safe).substr(start, end - start)))
            {
                safe.insert(start, 1, '_');
                ++end;
            }
            start = end + 1;
        }
        std::string curDir(dir.ends_with('/') ? dir.substr(0, dir.size() - 1) : dir);
        size_t pos = 0;
        for (size_t slash = safe.find('/', pos); slash != std::string::npos; slash = safe.find('/', pos))
        {
            const std::string k_Base = safe.substr(pos, slash - pos);
            std::string seg = k_Base;
            std::string cand = curDir;
            cand += '/';
            cand += seg;
            for (int n = 2; m_Taken.contains(k_Fold(cand)); ++n)
            {
                seg = k_Base;
                seg += '-';
                seg += std::to_string(n);
                cand = curDir;
                cand += '/';
                cand += seg;
            }
            curDir = std::move(cand);
            pos = slash + 1;
        }
        const std::string k_Leaf = safe.substr(pos);
        std::string path = curDir;
        path += '/';
        path += k_Leaf;
        path += ".html";
        for (int n = 2; m_Taken.contains(k_Fold(path)) || m_TakenDirs.contains(k_Fold(path)); ++n)
        {
            path = curDir;
            path += '/';
            path += k_Leaf;
            path += '-';
            path += std::to_string(n);
            path += ".html";
        }
        m_Taken.insert(k_Fold(path));
        for (size_t slash = path.find('/'); slash != std::string::npos; slash = path.find('/', slash + 1))
        {
            m_TakenDirs.insert(k_Fold(path.substr(0, slash)));
        }
        return path;
    }

    static auto Find(const ModuleDoc& module, std::string_view name) -> const Item*
    {
        for (const auto& item : module.m_Items)
        {
            if (item.m_Name == name)
            {
                return &item;
            }
        }
        return nullptr;
    }
    static auto OwnedByType(const ModuleDoc& module, const Item& member) -> bool
    {
        const auto k_Sep = MemberSeparator(member.m_Name);
        const Item* owner = Find(module, member.m_Name.substr(0, k_Sep.first));
        return owner && IsType(owner->m_Kind);
    }
    auto TypePage(const ModuleDoc& module, std::string_view name) const -> std::string
    {
        return m_Urls.at(module.m_Path + "::" + std::string(name));
    }

    auto AnchorOf(std::string_view id) const -> std::string
    {
        const auto& url = m_Urls.find(id)->second;
        return url.substr(url.find('#') + 1);
    }

    // Heading ids of a doc body that equal an item anchor on the same page become
    // `doc-<id>`, so a
    // `## get` never shadows the item `get`. Links stay: `](#get)` names the item
    // (the anchor the page owns), `](#doc-get)` the heading. D350: a heading id
    // an earlier body on the same page already holds takes `-2`, `-3`, ... D352:
    // the page's taken ids reset when the page starts rendering (begin_page), so
    // a page renders the same however often or in whatever order pages render.
    auto RenameHeadings(std::string html, std::string_view pagePath) const -> std::string
    {
        static const std::set<std::string, std::less<>> k_None;
        const auto k_Taken = m_Anchors.find(pagePath);
        return DedupeHeadingIds(std::move(html), k_Taken == m_Anchors.end() ? k_None : k_Taken->second,
                                m_Headings[std::string(pagePath)]);
    }

    void BeginPage(std::string_view pagePath) const
    {
        m_Headings[std::string(pagePath)].clear();
    }

    auto Href(std::string_view id, std::string_view page) const -> std::string
    {
        const auto k_Found = m_Urls.find(id);
        return k_Found == m_Urls.end() ? std::string() : Up(page) + k_Found->second;
    }

    auto Page(std::string_view title, std::string_view pagePath, std::string_view module, const std::string& body) const
        -> std::string
    {
        std::string nav = "<a href=\"" + Up(pagePath) + "index.html\">" + Escape(m_Package) + "</a>";
        if (!module.empty())
        {
            nav += " :: <a href=\"" + Href(module, pagePath) + "\">" + Escape(module) + "</a>";
        }
        const auto k_Root = Up(pagePath);
        // Search box stays hidden unless search.js runs (the site works with JS
        // off).
        nav += " <a class=\"all\" href=\"" + k_Root +
               "all.html\">All items</a><input id=\"agni-search\" type=\"search\" "
               "placeholder=\"Search\" aria-label=\"Search\" hidden><ul "
               "id=\"agni-results\"></ul>";
        return "<!doctype html>\n<html lang=\"en\"><head><meta "
               "charset=\"utf-8\"><meta "
               "name=\"viewport\" content=\"width=device-width, "
               "initial-scale=1\"><title>" +
               Escape(title) + " - " + Escape(m_Package) + " docs</title><style>" + std::string(k_Style) +
               "</style></head>\n<body><header>" + nav + "</header><main>\n" + body + "</main><script src=\"" + k_Root +
               "search-index.js\"></script><script src=\"" + k_Root + "search.js\" data-root=\"" + k_Root +
               "\"></script></body></html>\n";
    }

    // Markdown body with `{@link}` mapped to `<a>` (history.md#crux-doc Step 5
    // note): links outside fences and code spans (same rule as doc_links) become
    // placeholders, render_markdown runs, then the placeholders become anchors. A
    // body the subset rejects falls back to escaped text (D325).
    auto Body(std::string_view text, const Block& block, std::string_view pagePath) const -> std::string
    {
        std::string source;
        std::vector<std::string> anchors;
        std::vector<std::string> urls;
        // A marker the body cannot already contain, so literal text never turns
        // into a link.
        std::string marker = "AGNIDOCLINK";
        while (text.find(marker) != std::string_view::npos)
        {
            marker += 'X';
        }
        bool fence = false;
        bool code = false;
        for (size_t line = 0; line <= text.size();)
        {
            const size_t k_End = std::min(text.find('\n', line), text.size());
            const std::string_view k_Row = text.substr(line, k_End - line);
            const auto k_First = k_Row.find_first_not_of(" \t\r");
            const std::string_view k_Stripped = k_First == std::string_view::npos ? "" : k_Row.substr(k_First);
            if (k_Stripped.starts_with("```"))
            {
                fence = !fence;
                code = false;
            }
            else if (k_Stripped.empty())
            {
                code = false;
            }
            for (size_t at = 0; at < k_Row.size();)
            {
                const size_t k_Open = k_Row.find("{@link", at);
                const bool k_Live = !fence && !k_Stripped.starts_with("```");
                if (k_Open == std::string_view::npos || !k_Live)
                {
                    for (const char k_C : k_Row.substr(at))
                    {
                        code = code != (k_Live && k_C == '`');
                    }
                    source += k_Row.substr(at);
                    break;
                }
                for (const char k_C : k_Row.substr(at, k_Open - at))
                {
                    code = code != (k_C == '`');
                }
                source += k_Row.substr(at, k_Open - at);
                const size_t k_Start = k_Open + 6;
                const size_t k_Close = k_Row.find('}', k_Start);
                const bool k_Spaced = k_Start < k_Row.size() && (k_Row[k_Start] == ' ' || k_Row[k_Start] == '\t');
                if (code || k_Close == std::string_view::npos || !k_Spaced)
                {
                    source += "{@link";
                    at = k_Start;
                    continue;
                }
                auto inner = k_Row.substr(k_Start, k_Close - k_Start);
                const auto k_Lead = inner.find_first_not_of(" \t");
                inner = k_Lead == std::string_view::npos ? "" : inner.substr(k_Lead);
                const auto k_Split = inner.find_first_of(" \t");
                const std::string k_Path(inner.substr(0, k_Split));
                std::string label;
                if (k_Split != std::string_view::npos)
                {
                    const auto k_Rest = inner.substr(k_Split);
                    const auto k_A = k_Rest.find_first_not_of(" \t");
                    const auto k_B = k_Rest.find_last_not_of(" \t\r");
                    label = k_A == std::string_view::npos ? "" : std::string(k_Rest.substr(k_A, k_B - k_A + 1));
                }
                std::string target;
                for (const auto& link : block.m_Links)
                {
                    if (link.m_Path == k_Path)
                    {
                        target = link.m_Target;
                        break;
                    }
                }
                const auto k_Url = Href(target, pagePath);
                const std::string k_Shown = label.empty() ? "<code>" + Escape(k_Path) + "</code>" : Escape(label);
                anchors.push_back(k_Url.empty() ? k_Shown : "<a href=\"" + Escape(k_Url) + "\">" + k_Shown + "</a>");
                urls.push_back(Escape(k_Url));
                if (source.ends_with("]("))
                {
                    source += '#'; // Markdown link target: `#...` passes the subset's rule
                }
                source += marker + std::to_string(anchors.size() - 1) + "Z";
                at = k_Close + 1;
            }
            source += '\n';
            line = k_End + 1;
        }
        const auto k_Rendered = Agni::Doc::RenderMarkdown(source);
        if (k_Rendered.m_Error)
        {
            return "<pre class=\"raw\">" + Escape(text) + "</pre>\n";
        }
        // Swap markers back by context: in text -> the anchor; inside a tag (a
        // Markdown link target such as `[text]({@link Point})`) -> the bare URL,
        // never markup in an attribute.
        const auto& html = k_Rendered.m_Html;
        std::string out;
        bool inTag = false;
        for (size_t at = 0; at < html.size();)
        {
            if (html.compare(at, marker.size(), marker) == 0)
            {
                const size_t k_Digits = at + marker.size();
                size_t end = k_Digits;
                while (end < html.size() && std::isdigit(static_cast<unsigned char>(html[end])))
                {
                    ++end;
                }
                if (end > k_Digits && end < html.size() && html[end] == 'Z')
                {
                    size_t i = 0;
                    const char* begin = html.data() + k_Digits;
                    const char* stop = html.data() + end;
                    const auto [k_Ptr, k_Ec] = std::from_chars(begin, stop, i);
                    if (k_Ec == std::errc{} && k_Ptr == stop && i < anchors.size())
                    {
                        if (inTag && out.ends_with('#'))
                        {
                            out.pop_back();
                        }
                        out += !inTag ? anchors[i] : urls[i].empty() ? "#" : urls[i];
                        at = end + 1;
                        continue;
                    }
                }
            }
            inTag = html[at] == '<' ? true : html[at] == '>' ? false : inTag;
            out += html[at++];
        }
        return RenameHeadings(std::move(out), pagePath);
    }

    // One-paragraph text (tag text, summaries) without the `<p>` wrapper.
    auto InlineText(std::string_view text, const Block& block, std::string_view pagePath) const -> std::string
    {
        auto out = Body(text, block, pagePath);
        while (out.ends_with('\n'))
        {
            out.pop_back();
        }
        if (out.starts_with("<p>") && out.ends_with("</p>") && out.find("<p>", 3) == std::string::npos)
        {
            out = out.substr(3, out.size() - 7);
        }
        return out;
    }

    auto Tags(const Block& block, std::string_view pagePath) const -> std::string
    {
        static const std::vector<std::pair<std::string_view, std::string_view>> k_Sections = {
            {"deprecated", "Deprecated"}, {"param", "Parameters"}, {"returns", "Returns"}, {"fails", "Fails"},
            {"panics", "Panics"},         {"see", "See also"},     {"since", "Since"},     {"example", "Examples"}};
        std::string out;
        for (const auto& [k_Name, k_Title] : k_Sections)
        {
            std::string rows;
            for (const auto& tag : block.m_Tags)
            {
                if (tag.m_Name != k_Name)
                {
                    continue;
                }
                if (k_Name == "see")
                {
                    std::string target;
                    for (const auto& link : block.m_Links)
                    {
                        if (link.m_Path == tag.m_Argument && !link.m_Target.empty())
                        {
                            target = Href(link.m_Target, pagePath);
                        }
                    }
                    const bool k_Url = tag.m_Argument.find("://") != std::string::npos;
                    const std::string k_Shown = "<code>" + Escape(tag.m_Argument) + "</code>";
                    if (k_Url && (tag.m_Argument.starts_with("http://") || tag.m_Argument.starts_with("https://")))
                    {
                        target = tag.m_Argument;
                    }
                    rows += "<li>" +
                            (target.empty() ? k_Shown : "<a href=\"" + Escape(target) + "\">" + k_Shown + "</a>") +
                            (tag.m_Text.empty() ? "" : " " + InlineText(tag.m_Text, block, pagePath)) + "</li>";
                }
                else if (k_Name == "example")
                {
                    if (tag.m_Argument.empty() && tag.m_Text.empty())
                    {
                        continue;
                    }
                    const std::string k_Lead =
                        tag.m_Argument.empty() ? "" : "<code>" + Escape(tag.m_Argument) + "</code>";
                    std::string bodyHtml = tag.m_Text.empty() ? "" : Body(tag.m_Text, block, pagePath);
                    while (bodyHtml.ends_with('\n'))
                    {
                        bodyHtml.pop_back();
                    }
                    rows += "<li>";
                    rows += k_Lead;
                    rows += bodyHtml;
                    rows += "</li>";
                }
                else
                {
                    const auto k_Text = tag.m_Argument.empty() ? tag.m_Text
                                        : tag.m_Text.empty()   ? tag.m_Argument
                                                               : tag.m_Argument + " " + tag.m_Text;
                    if (k_Name == "deprecated" && k_Text.empty())
                    {
                        continue;
                    }
                    const std::string k_Lead = k_Name == "param" || (k_Name == "fails" && !tag.m_Argument.empty())
                                                   ? "<code>" + Escape(tag.m_Argument) + "</code> "
                                                   : "";
                    const std::string k_Rest = k_Lead.empty() ? k_Text : tag.m_Text;
                    rows += "<li>" + k_Lead + InlineText(k_Rest, block, pagePath) + "</li>";
                }
            }
            if (!rows.empty())
            {
                out += "<h4>" + std::string(k_Title) + "</h4><ul>" + rows + "</ul>\n";
            }
        }
        return out;
    }

    static auto Badges(const Item& item) -> std::string
    {
        std::string out = item.m_Visibility == "pub"        ? ""
                          : item.m_Visibility == "pub(pkg)" ? "<span class=\"badge\">pub(pkg)</span>"
                                                            : "<span class=\"badge\">private</span>";
        for (const auto& target : item.m_Targets)
        {
            const auto k_Open = target.find("(\"");
            const auto k_Shown = k_Open != std::string::npos && target.ends_with("\")")
                                     ? target.substr(k_Open + 2, target.size() - k_Open - 4)
                                     : target;
            out += "<span class=\"badge\">" + Escape(k_Shown) + "</span>";
        }
        for (const auto& tag : item.m_Block.m_Tags)
        {
            if (tag.m_Name == "deprecated")
            {
                out += "<span class=\"badge deprecated\">deprecated</span>";
                break;
            }
        }
        return out;
    }

    // Signature with each known type name linked (same module first, else a
    // unique name).
    auto Signature(const Item& item, std::string_view module, std::string_view pagePath) const -> std::string
    {
        const auto& text = item.m_Signature;
        std::string out;
        const auto k_Word = [](char c)
        {
            return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
        };
        for (size_t at = 0; at < text.size();)
        {
            if (!k_Word(text[at]) || std::isdigit(static_cast<unsigned char>(text[at])))
            {
                out += Escape(text.substr(at, 1));
                ++at;
                continue;
            }
            size_t end = at;
            while (end < text.size() && (k_Word(text[end]) || (text.compare(end, 2, "::") == 0 &&
                                                               end + 2 < text.size() && k_Word(text[end + 2]))))
            {
                end += text.compare(end, 2, "::") == 0 ? 2 : 1;
            }
            const auto k_Token = text.substr(at, end - at);
            std::string id;
            const std::string k_Local = std::string(module) + "::" + std::string(k_Token);
            if (m_TypeIds.contains(k_Local))
            {
                id = k_Local;
            }
            else if (m_TypeIds.contains(k_Token))
            {
                id = k_Token;
            }
            else if (const auto k_Found = m_TypesByName.find(k_Token);
                     k_Found != m_TypesByName.end() && k_Found->second.size() == 1)
            {
                id = k_Found->second[0];
            }
            if (!id.empty() && id != item.m_Id)
            {
                out += "<a href=\"" + Escape(Href(id, pagePath)) + "\">" + Escape(k_Token) + "</a>";
            }
            else
            {
                out += Escape(k_Token);
            }
            at = end;
        }
        return out;
    }

    auto SourceLink(const Item& item, std::string_view pagePath) -> std::string
    {
        if (!m_Sources.contains(item.m_File))
        {
            return "";
        }
        const auto k_Source = m_SourcePages.find(item.m_File);
        if (k_Source == m_SourcePages.end())
        {
            return "";
        }
        m_UsedFiles[item.m_File] = true;
        return "<a class=\"src-link\" href=\"" + Up(pagePath) + Escape(k_Source->second) + "#L" +
               std::to_string(item.m_Line) + "\">source</a>";
    }

    static auto ContractHtml(const Item& item) -> std::string
    {
        if (!item.m_Contract)
        {
            return "";
        }
        const auto& c = *item.m_Contract;
        return "<div class=\"contract-card\"><span "
               "class=\"contract-label\">Contract</span>"
               "<span class=\"contract-pill\">alloc: " +
               Escape(c.m_Alloc) + "</span><span class=\"contract-pill\">panics: " + Escape(c.m_Panics) +
               "</span><span class=\"contract-pill\">blocks: " + Escape(c.m_Blocks) +
               "</span><span class=\"contract-pill\">thread: " + Escape(c.m_Thread) + "</span></div>";
    }

    auto Detail(const Item& item, std::string_view anchor, std::string_view module, std::string_view pagePath)
        -> std::string
    {
        return "<section class=\"item\" id=\"" + Escape(anchor) + "\">" + SourceLink(item, pagePath) +
               "<pre class=\"sig\"><code>" + Signature(item, module, pagePath) + "</code></pre>" + Badges(item) +
               ContractHtml(item) + Body(item.m_Block.m_Doc, item.m_Block, pagePath) + Tags(item.m_Block, pagePath) +
               "</section>\n";
    }

    auto Table(const std::vector<const Item*>& items, std::string_view title, std::string_view pagePath) const
        -> std::string
    {
        if (items.empty())
        {
            return "";
        }
        std::string out = "<h2>" + std::string(title) + "</h2><table>";
        for (const auto* item : items)
        {
            const auto k_Sep = MemberSeparator(item->m_Name);
            const auto k_Name =
                k_Sep.first == std::string_view::npos ? item->m_Name : item->m_Name.substr(k_Sep.first + k_Sep.second);
            out += "<tr><td><a href=\"" + Escape(Href(item->m_Id, pagePath)) + "\"><code>" + Escape(k_Name) +
                   "</code></a>" + Badges(*item) + "</td><td>" +
                   InlineText(item->m_Block.m_Summary, item->m_Block, pagePath) + "</td></tr>";
        }
        return out + "</table>\n";
    }

    struct Entry
    {
        std::string m_Path, m_Kind, m_Summary;
    };
    // Every module + item, sorted by path (the JSON `index[]` order); summary =
    // plain text (plain_text: `{@link X}` -> X, code spans -> their text,
    // emphasis marks dropped).
    auto Entries() const -> std::vector<Entry>
    {
        std::vector<Entry> out;
        for (const auto& module : m_Modules)
        {
            out.push_back({module.m_Path, "module", PlainText(module.m_Block.m_Summary)});
            for (const auto& item : module.m_Items)
            {
                out.push_back({item.m_Id, item.m_Kind, PlainText(item.m_Block.m_Summary)});
            }
        }
        std::stable_sort(out.begin(), out.end(),
                         [](const Entry& a, const Entry& b)
                         {
                             return a.m_Path < b.m_Path;
                         });
        return out;
    }

    auto AllPage() const -> std::string
    {
        BeginPage("all.html");
        std::string out = "<h1>All items</h1><table>";
        for (const auto& entry : Entries())
        {
            out += "<tr><td><a href=\"" + Escape(Href(entry.m_Path, "all.html")) + "\"><code>" + Escape(entry.m_Path) +
                   "</code></a></td><td class=\"muted\">" + Escape(entry.m_Kind) + "</td><td>" +
                   Escape(entry.m_Summary) + "</td></tr>";
        }
        return Page("All items", "all.html", "", out + "</table>\n");
    }

    // `[path, kind, summary, url]` rows (history.md#crux-doc "HTML site"); url
    // relative to the root. A path without a page is left out (an empty url would
    // link to the site root).
    auto SearchIndex() const -> std::string
    {
        std::string out = "window.AGNI_SEARCH = [\n";
        for (const auto& entry : Entries())
        {
            const auto k_Url = m_Urls.find(entry.m_Path);
            if (k_Url == m_Urls.end() || k_Url->second.empty())
            {
                continue;
            }
            out += "[" + Agni::Support::JsonString(entry.m_Path) + "," + Agni::Support::JsonString(entry.m_Kind) + "," +
                   Agni::Support::JsonString(entry.m_Summary) + "," + Agni::Support::JsonString(k_Url->second) + "],\n";
        }
        return out + "];\n";
    }

    auto Index() const -> std::string
    {
        BeginPage("index.html");
        std::string bodyHtml = "<h1>" + Escape(m_Package) +
                               (m_Version.empty() ? "" : " <span class=\"muted\">" + Escape(m_Version) + "</span>") +
                               "</h1>\n";
        if (!m_Modules.empty())
        {
            bodyHtml += Body(m_Modules[0].m_Block.m_Doc, m_Modules[0].m_Block, "index.html");
        }
        bodyHtml += "<h2>Modules</h2><table>";
        for (const auto& module : m_Modules)
        {
            bodyHtml += "<tr><td><a href=\"" + Escape(m_Urls.at(module.m_Path)) + "\"><code>" + Escape(module.m_Path) +
                        "</code></a></td><td>" + InlineText(module.m_Block.m_Summary, module.m_Block, "index.html") +
                        "</td></tr>";
        }
        bodyHtml += "</table>\n";
        return Page(m_Package, "index.html", "", bodyHtml);
    }

    auto ModulePage(const ModuleDoc& module) -> std::string
    {
        const auto& path = m_Urls.at(module.m_Path);
        BeginPage(path);
        std::string out = "<h1>module <code>" + Escape(module.m_Path) + "</code></h1>\n" +
                          Body(module.m_Block.m_Doc, module.m_Block, path) + Tags(module.m_Block, path);
        static const std::vector<std::pair<std::string_view, std::string_view>> k_Inds = {
            {"struct", "Structs"},  {"enum", "Enums"},        {"interface", "Interfaces"}, {"fn", "Functions"},
            {"const", "Constants"}, {"type", "Type aliases"}, {"global", "Globals"}};
        for (const auto& [k_Kind, k_Title] : k_Inds)
        {
            std::vector<const Item*> rows;
            for (const auto& item : module.m_Items)
            {
                if (item.m_Kind == k_Kind)
                {
                    rows.push_back(&item);
                }
            }
            out += Table(rows, k_Title, path);
        }
        for (const auto& item : module.m_Items)
        {
            const auto k_Sep = MemberSeparator(item.m_Name);
            if (k_Sep.first == std::string_view::npos ? !IsType(item.m_Kind) : !OwnedByType(module, item))
            { // e.g. alias methods
                out += Detail(item, AnchorOf(item.m_Id), module.m_Path, path);
            }
        }
        return Page("module " + module.m_Path, path, "", out);
    }

    auto TypePageHtml(const ModuleDoc& module, const Item& type, const std::string& path) -> std::string
    {
        BeginPage(path);
        std::string out = "<h1>" + Escape(type.m_Kind) + " <code>" + Escape(type.m_Id) + "</code>" + Badges(type) +
                          "</h1>\n" + SourceLink(type, path) + "<pre class=\"sig\"><code>" +
                          Signature(type, module.m_Path, path) + "</code></pre>" +
                          Body(type.m_Block.m_Doc, type.m_Block, path) + Tags(type.m_Block, path);
        std::vector<const Item*> fields;
        std::vector<const Item*> variants;
        std::vector<const Item*> methods;
        const std::string k_Prefix = type.m_Name + ".";
        const std::string k_ColonPrefix = type.m_Name + "::";
        for (const auto& item : module.m_Items)
        {
            if (item.m_Name.starts_with(k_Prefix) || item.m_Name.starts_with(k_ColonPrefix))
            {
                (item.m_Kind == "field" ? fields : item.m_Kind == "variant" ? variants : methods).push_back(&item);
            }
        }
        out += Table(fields, "Fields", path) + Table(variants, "Variants", path) + Table(methods, "Methods", path);
        for (const auto* list : {&fields, &variants, &methods})
        {
            for (const auto* item : *list)
            {
                out += Detail(*item, AnchorOf(item->m_Id), module.m_Path, path);
            }
        }
        return Page(type.m_Kind + " " + type.m_Id, path, module.m_Path, out);
    }

    auto SourcePage(const std::string& file, std::string_view text, const std::string& path) const -> std::string
    {
        std::string out = "<h1><code>" + Escape(file) + "</code></h1>\n<pre class=\"source\">";
        size_t number = 1;
        for (size_t line = 0; line <= text.size(); ++number)
        {
            const size_t k_End = std::min(text.find('\n', line), text.size());
            if (line == text.size() && line != 0)
            {
                break;
            }
            auto row = text.substr(line, k_End - line);
            if (row.ends_with('\r'))
            {
                row.remove_suffix(1);
            }
            const auto k_N = std::to_string(number);
            out += "<span id=\"L";
            out += k_N;
            out += "\"><a class=\"n\" href=\"#L";
            out += k_N;
            out += "\">";
            out += k_N;
            out += "</a>";
            out += Escape(row);
            out += "</span>";
            line = k_End + 1;
        }
        return Page(file, path, "", out + "</pre>\n");
    }
};

} // namespace

auto DedupeHeadingIds(std::string html, const std::set<std::string, std::less<>>& items,
                      std::set<std::string, std::less<>>& used) -> std::string
{
    std::set<std::string, std::less<>> ids;
    for (size_t at = 0; (at = html.find("<h", at)) != std::string::npos; ++at)
    {
        if (at + 8 < html.size() && html.compare(at + 3, 5, " id=\"") == 0)
        {
            ids.insert(html.substr(at + 8, html.find('"', at + 8) - at - 8));
        }
    }
    std::set<std::string, std::less<>> finals;
    for (const auto& id : std::set<std::string, std::less<>>(ids))
    {
        const bool k_Item = items.contains(id);
        if (!k_Item && !used.contains(id))
        {
            finals.insert(id);
            continue;
        }
        const std::string k_Base = k_Item ? "doc-" + id : id;
        std::string fresh = k_Base;
        for (int n = 2; ids.contains(fresh) || items.contains(fresh) || used.contains(fresh) || finals.contains(fresh);
             ++n)
        {
            fresh = k_Base + "-" + std::to_string(n);
        }
        finals.insert(fresh);
        ids.insert(fresh);
        const std::string k_From = "id=\"" + id + "\"";
        const std::string k_To = "id=\"" + fresh + "\"";
        for (size_t at = 0; (at = html.find(k_From, at)) != std::string::npos; at += k_To.size())
        {
            html.replace(at, k_From.size(), k_To);
        }
    }
    used.insert(finals.begin(), finals.end());
    return html;
}

auto ModuleStem(std::string_view moduleId) -> std::string
{
    std::string out;
    for (size_t at = 0; at < moduleId.size(); ++at)
    {
        if (moduleId.compare(at, 2, "::") == 0)
        {
            out += '.';
            ++at;
        }
        else
        {
            out += moduleId[at];
        }
    }
    return out;
}

auto RenderSite(std::string_view docJson, const SourceTexts& sources) -> Site
{
    Site site;
    Agni::Protocol::JsonLimits limits;
    limits.m_MaxArray = limits.m_MaxNodes = size_t{1} << 26U;
    limits.m_MaxString = size_t{1} << 28U;
    auto parsed = Agni::Protocol::TryParseJson(docJson, limits);
    if (!parsed.m_Value)
    {
        site.m_Error = "malformed doc JSON: " + parsed.m_Error;
        return site;
    }
    const auto& root = *parsed.m_Value;
    std::string package = "docs";
    std::string version;
    if (const auto* info = root.Get("package"); info && info->StringAt("name"))
    {
        package = *info->StringAt("name");
    }
    if (const auto* info = root.Get("package"); info && info->StringAt("version"))
    {
        version = *info->StringAt("version");
    }
    std::vector<ModuleDoc> modules;
    std::set<std::string, std::less<>> ids;
    if (const auto* list = root.Get("modules"); list && list->IsArray())
    {
        for (const auto& entry : list->Items())
        {
            ModuleDoc module{Str(entry, "path"), ReadBlock(entry), {}};
            if (const auto* items = entry.Get("items"); items && items->IsArray())
            {
                for (const auto& value : items->Items())
                {
                    Item item{Str(value, "id"),
                              Str(value, "kind"),
                              Str(value, "name"),
                              Str(value, "signature"),
                              Str(value, "file"),
                              Str(value, "visibility"),
                              {},
                              value.IntegerAt("line").value_or(0),
                              ReadBlock(value),
                              std::nullopt};
                    if (const auto* contract = value.Get("contract"); contract && contract->IsObject())
                    {
                        item.m_Contract = ContractInfo{Str(*contract, "alloc"), Str(*contract, "panics"),
                                                       Str(*contract, "blocks"), Str(*contract, "thread")};
                    }
                    if (const auto* targets = value.Get("targets"); targets && targets->IsArray())
                    {
                        for (const auto& target : targets->Items())
                        {
                            if (target.IsString())
                            {
                                item.m_Targets.push_back(target.Text());
                            }
                        }
                    }
                    // Type pages are keyed `module::Type`: any other id would leave the
                    // page unnamed, so the JSON is refused, never rendered half-way.
                    if (IsType(item.m_Kind) && (MemberSeparator(item.m_Name).first != std::string_view::npos ||
                                                item.m_Id != module.m_Path + "::" + item.m_Name))
                    {
                        site.m_Error = "malformed doc JSON: type id `" + item.m_Id + "` is not `" + module.m_Path +
                                       "::" + item.m_Name + "`";
                        return site;
                    }
                    // Members are `module::Type.member` (or `module::Type::assoc`); ids are unique (a link target
                    // and a page url per id: the last of a duplicate would silently
                    // win).
                    if (MemberSeparator(item.m_Name).first != std::string_view::npos &&
                        item.m_Id != module.m_Path + "::" + item.m_Name)
                    {
                        site.m_Error = "malformed doc JSON: member id `" + item.m_Id + "` is not `" + module.m_Path +
                                       "::" + item.m_Name + "`";
                        return site;
                    }
                    if (!ids.insert(item.m_Id).second)
                    {
                        site.m_Error = "malformed doc JSON: duplicate id `" + item.m_Id + "`";
                        return site;
                    }
                    module.m_Items.push_back(std::move(item));
                }
            }
            modules.push_back(std::move(module));
        }
    }
    site.m_Pages = Renderer(std::move(package), std::move(version), std::move(modules), sources).Run();
    return site;
}

} // namespace Agni::Doc
