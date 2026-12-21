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

namespace Agni::doc {
namespace {

using Agni::Protocol::Json;

// Light / dark tokens shared with the manual site (scripts/build_manual.py
// STYLE).
constexpr std::string_view kStyle = R"css(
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
#crux-search { margin-left:1rem; padding:.15rem .4rem; font:inherit; background:var(--bg); color:var(--fg);
  border:1px solid var(--line); border-radius:3px; }
#crux-results { list-style:none; margin:.3rem 0 0; padding:0; max-width:60rem; }
#crux-results li { padding:.1rem 0; }
)css";

// Vanilla search over search-index.js (no deps): prefix matches first, then
// substring.
constexpr std::string_view kSearchScript = R"js((function () {
  var me = document.currentScript, root = (me && me.getAttribute("data-root")) || "";
  var box = document.getElementById("crux-search"), list = document.getElementById("crux-results");
  var rows = window.CRUX_SEARCH;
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

std::string Escape(std::string_view text) {
  std::string out;
  for (char c : text) {
    switch (c) {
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
        out += c;
    }
  }
  return out;
}

std::string Str(const Json& value, std::string_view key) {
  const auto* text = value.StringAt(key);
  return text ? *text : std::string();
}

struct Tag {
  std::string name, argument, text;
};
struct Link {
  std::string path, label, target;
};
struct Block {
  std::string summary, doc;
  std::vector<Tag> tags;
  std::vector<Link> links;
};
struct ContractInfo {
  std::string alloc, panics, blocks, thread;
};
struct Item {
  std::string id, kind, name, signature, file;
  bool is_public = false;
  std::vector<std::string> targets;
  int64_t line = 0;
  Block block;
  std::optional<ContractInfo> contract;
};
struct ModuleDoc {
  std::string path;
  Block block;
  std::vector<Item> items;
};

Block ReadBlock(const Json& value) {
  Block block{Str(value, "summary"), Str(value, "doc"), {}, {}};
  if (const auto* tags = value.Get("tags"); tags && tags->IsArray()) {
    for (const auto& tag : tags->Items()) {
      block.tags.push_back(
          {Str(tag, "name"), Str(tag, "argument"), Str(tag, "text")});
    }
  }
  if (const auto* links = value.Get("links"); links && links->IsArray()) {
    for (const auto& link : links->Items()) {
      block.links.push_back(
          {Str(link, "path"), Str(link, "label"), Str(link, "target")});
    }
  }
  return block;
}

// `a/b.agni` -> a safe relative page path below `src/` (no `..`, no drive or
// root, plain bytes).
std::string SourceStem(std::string_view file) {
  std::string out, segment;
  auto flush = [&] {
    if (!segment.empty() && segment != "." && segment != "..") {
      out += (out.empty() ? "" : "/") + segment;
    }
    segment.clear();
  };
  for (char c : file) {
    if (c == '/' || c == '\\') {
      flush();
    } else {
      auto byte = static_cast<unsigned char>(c);
      segment +=
          std::isalnum(byte) || c == '.' || c == '-' || c == '_' ? c : '_';
    }
  }
  flush();
  return out.empty() ? "source" : out;
}

std::string Up(std::string_view page) {
  std::string out;
  for (char c : page) {
    if (c == '/') {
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
bool WindowsDevice(std::string_view segment) {
  std::string base(segment.substr(0, segment.find('.')));
  for (auto& c : base) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  if (base == "con" || base == "prn" || base == "aux" || base == "nul") {
    return true;
  }
  return base.size() == 4 &&
         (base.starts_with("com") || base.starts_with("lpt")) &&
         base[3] >= '1' && base[3] <= '9';
}

bool IsType(std::string_view kind) {
  return kind == "struct" || kind == "enum" || kind == "interface";
}

class Renderer {
 public:
  Renderer(std::string package, std::string version,
           std::vector<ModuleDoc> modules, const SourceTexts& sources)
      : package_(std::move(package)),
        version_(std::move(version)),
        modules_(std::move(modules)),
        sources_(sources) {
    // Page paths first (D327): stems are claimed case-folded, so `Foo` / `foo`
    // or `a b.agni` / `a_b.agni` never land on one file on a case-insensitive
    // file system.
    for (const auto& module : modules_) {
      urls_[module.path] = Claim("m/", ModuleStem(module.path));
      for (const auto& item : module.items) {
        if (IsType(item.kind) && item.name.find('.') == std::string::npos) {
          urls_[item.id] =
              Claim("t/", ModuleStem(module.path) + "." + item.name);
        }
      }
    }
    for (const auto& [file, text] : sources_) {
      source_pages_[file] = Claim("src/", SourceStem(file));
    }
    // Anchors: free items claim `#name` first; a member takes `#member` unless
    // that is taken on its page (a field and a method of one type, an alias
    // method against a free item), then `#Owner.member`: no identifier-only
    // free anchor and no Markdown heading id holds a `.`, so the second form
    // cannot clash either.
    for (const auto& module : modules_) {
      const std::string module_url = urls_[module.path];
      for (const auto& item : module.items) {
        if (item.name.find('.') != std::string::npos) {
          continue;
        }
        if (!IsType(item.kind)) {  // types have their own page, claimed above
          anchors_[module_url].insert(item.name);
          urls_[item.id] = module_url + "#" + item.name;
        }
        if (IsType(item.kind) || item.kind == "type") {
          types_by_name_[item.name].push_back(item.id);
          type_ids_.insert(item.id);
        }
      }
      for (const auto& item : module.items) {
        auto dot = item.name.find('.');
        if (dot == std::string::npos) {
          continue;
        }
        const std::string owner = item.name.substr(0, dot);
        const Item* type = find(module, owner);
        const std::string page_url =
            type && IsType(type->kind) ? TypePage(module, owner) : module_url;
        auto& taken = anchors_[page_url];
        std::string anchor = item.name.substr(dot + 1);
        if (!taken.insert(anchor).second) {
          anchor = item.name;
          taken.insert(anchor);
        }
        std::string url = page_url;
        url += '#';
        url += anchor;
        urls_[item.id] = std::move(url);
      }
    }
  }

  std::vector<SitePage> Run() {
    std::vector<SitePage> pages;
    pages.push_back({"index.html", Index()});
    pages.push_back({"all.html", AllPage()});
    pages.push_back({"search-index.js", SearchIndex()});
    pages.push_back({"search.js", std::string(kSearchScript)});
    for (const auto& module : modules_) {
      pages.push_back({urls_[module.path], ModulePage(module)});
      for (const auto& item : module.items) {
        if (IsType(item.kind)) {
          auto page = TypePage(module, item.name);
          pages.push_back({page, TypePageHtml(module, item, page)});
        }
      }
    }
    for (const auto& [file, text] : sources_) {
      if (used_files_.contains(file)) {
        const auto& page = source_pages_.at(file);
        pages.push_back({page, SourcePage(file, text, page)});
      }
    }
    return pages;
  }

 private:
  std::string package_, version_;
  std::vector<ModuleDoc> modules_;
  const SourceTexts& sources_;
  std::map<std::string, std::string, std::less<>> urls_;
  std::map<std::string, std::vector<std::string>, std::less<>> types_by_name_;
  std::set<std::string, std::less<>> type_ids_;
  std::map<std::string, bool, std::less<>> used_files_;
  std::map<std::string, std::string, std::less<>>
      source_pages_;                          // file -> page path
  std::set<std::string, std::less<>> taken_;  // case-folded page paths
  std::map<std::string, std::set<std::string, std::less<>>, std::less<>>
      anchors_;  // page -> ids
  // Page -> heading ids earlier bodies on it took (D350); reset per page render
  // (D352).
  mutable std::map<std::string, std::set<std::string, std::less<>>, std::less<>>
      headings_;

  // `dir + stem + ".html"`, with `-2`, `-3`, ... when the case-folded path is
  // taken.
  std::string Claim(std::string_view dir, const std::string& stem) {
    auto fold = [](std::string text) {
      for (auto& c : text) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      }
      return text;
    };
    // Stems come from JSON names: plain bytes only, `/` only in source stems
    // (already safe), so a crafted module / type name can never leave DIR
    // (`..`, `\`, `:`, drive letters).
    std::string safe;
    for (char c : stem) {
      auto byte = static_cast<unsigned char>(c);
      bool keep = std::isalnum(byte) || c == '.' || c == '-' || c == '_' ||
                  (c == '/' && dir == "src/");
      safe += keep ? c : '_';
    }
    if (safe.empty() || safe.front() == '.') {
      safe.insert(safe.begin(), '_');
    }
    // `con` -> `_con` (each segment of a source stem too: `src/nul/x.agni`)
    for (size_t start = 0; start <= safe.size();) {
      size_t end = safe.find('/', start);
      end = end == std::string::npos ? safe.size() : end;
      if (WindowsDevice(std::string_view(safe).substr(start, end - start))) {
        safe.insert(start, 1, '_');
        ++end;
      }
      start = end + 1;
    }
    std::string path = std::string(dir) + safe + ".html";
    for (int n = 2; taken_.contains(fold(path)); ++n) {
      path = std::string(dir) + safe + "-" + std::to_string(n) + ".html";
    }
    taken_.insert(fold(path));
    return path;
  }

  static const Item* find(const ModuleDoc& module, std::string_view name) {
    for (const auto& item : module.items) {
      if (item.name == name) {
        return &item;
      }
    }
    return nullptr;
  }
  static bool OwnedByType(const ModuleDoc& module, const Item& member) {
    const Item* owner =
        find(module, member.name.substr(0, member.name.find('.')));
    return owner && IsType(owner->kind);
  }
  std::string TypePage(const ModuleDoc& module, std::string_view name) const {
    return urls_.at(module.path + "::" + std::string(name));
  }

  std::string AnchorOf(std::string_view id) const {
    const auto& url = urls_.find(id)->second;
    return url.substr(url.find('#') + 1);
  }

  // Heading ids of a doc body that equal an item anchor on the same page become
  // `doc-<id>`, so a
  // `## get` never shadows the item `get`. Links stay: `](#get)` names the item
  // (the anchor the page owns), `](#doc-get)` the heading. D350: a heading id
  // an earlier body on the same page already holds takes `-2`, `-3`, ... D352:
  // the page's taken ids reset when the page starts rendering (begin_page), so
  // a page renders the same however often or in whatever order pages render.
  std::string RenameHeadings(std::string html,
                             std::string_view page_path) const {
    static const std::set<std::string, std::less<>> kNone;
    auto taken = anchors_.find(page_path);
    return DedupeHeadingIds(std::move(html),
                            taken == anchors_.end() ? kNone : taken->second,
                            headings_[std::string(page_path)]);
  }

  void BeginPage(std::string_view page_path) const {
    headings_[std::string(page_path)].clear();
  }

  std::string Href(std::string_view id, std::string_view page) const {
    auto found = urls_.find(id);
    return found == urls_.end() ? std::string() : Up(page) + found->second;
  }

  std::string Page(std::string_view title, std::string_view page_path,
                   std::string_view module, const std::string& body) const {
    std::string nav = "<a href=\"" + Up(page_path) + "index.html\">" +
                      Escape(package_) + "</a>";
    if (!module.empty()) {
      nav += " :: <a href=\"" + Href(module, page_path) + "\">" +
             Escape(module) + "</a>";
    }
    const auto root = Up(page_path);
    // Search box stays hidden unless search.js runs (the site works with JS
    // off).
    nav += " <a class=\"all\" href=\"" + root +
           "all.html\">All items</a><input id=\"crux-search\" type=\"search\" "
           "placeholder=\"Search\" aria-label=\"Search\" hidden><ul "
           "id=\"crux-results\"></ul>";
    return "<!doctype html>\n<html lang=\"en\"><head><meta "
           "charset=\"utf-8\"><meta "
           "name=\"viewport\" content=\"width=device-width, "
           "initial-scale=1\"><title>" +
           Escape(title) + " - " + Escape(package_) + " docs</title><style>" +
           std::string(kStyle) + "</style></head>\n<body><header>" + nav +
           "</header><main>\n" + body + "</main><script src=\"" + root +
           "search-index.js\"></script><script src=\"" + root +
           "search.js\" data-root=\"" + root + "\"></script></body></html>\n";
  }

  // Markdown body with `{@link}` mapped to `<a>` (history.md#crux-doc Step 5
  // note): links outside fences and code spans (same rule as doc_links) become
  // placeholders, render_markdown runs, then the placeholders become anchors. A
  // body the subset rejects falls back to escaped text (D325).
  std::string Body(std::string_view text, const Block& block,
                   std::string_view page_path) const {
    std::string source;
    std::vector<std::string> anchors, urls;
    // A marker the body cannot already contain, so literal text never turns
    // into a link.
    std::string marker = "CRUXDOCLINK";
    while (text.find(marker) != std::string_view::npos) {
      marker += 'X';
    }
    bool fence = false, code = false;
    for (size_t line = 0; line <= text.size();) {
      size_t end = std::min(text.find('\n', line), text.size());
      std::string_view row = text.substr(line, end - line);
      auto first = row.find_first_not_of(" \t\r");
      std::string_view stripped =
          first == std::string_view::npos ? "" : row.substr(first);
      if (stripped.starts_with("```")) {
        fence = !fence;
        code = false;
      } else if (stripped.empty()) {
        code = false;
      }
      for (size_t at = 0; at < row.size();) {
        size_t open = row.find("{@link", at);
        bool live = !fence && !stripped.starts_with("```");
        if (open == std::string_view::npos || !live) {
          for (char c : row.substr(at)) {
            code = code != (live && c == '`');
          }
          source += row.substr(at);
          break;
        }
        for (char c : row.substr(at, open - at)) {
          code = code != (c == '`');
        }
        source += row.substr(at, open - at);
        size_t start = open + 6;
        size_t close = row.find('}', start);
        bool spaced =
            start < row.size() && (row[start] == ' ' || row[start] == '\t');
        if (code || close == std::string_view::npos || !spaced) {
          source += "{@link";
          at = start;
          continue;
        }
        auto inner = row.substr(start, close - start);
        auto lead = inner.find_first_not_of(" \t");
        inner = lead == std::string_view::npos ? "" : inner.substr(lead);
        auto split = inner.find_first_of(" \t");
        std::string path(inner.substr(0, split));
        std::string label;
        if (split != std::string_view::npos) {
          auto rest = inner.substr(split);
          auto a = rest.find_first_not_of(" \t");
          auto b = rest.find_last_not_of(" \t\r");
          label = a == std::string_view::npos
                      ? ""
                      : std::string(rest.substr(a, b - a + 1));
        }
        std::string target;
        for (const auto& link : block.links) {
          if (link.path == path) {
            target = link.target;
            break;
          }
        }
        auto url = Href(target, page_path);
        std::string shown =
            label.empty() ? "<code>" + Escape(path) + "</code>" : Escape(label);
        anchors.push_back(url.empty() ? shown
                                      : "<a href=\"" + Escape(url) + "\">" +
                                            shown + "</a>");
        urls.push_back(Escape(url));
        if (source.ends_with("](")) {
          source +=
              '#';  // Markdown link target: `#...` passes the subset's rule
        }
        source += marker + std::to_string(anchors.size() - 1) + "Z";
        at = close + 1;
      }
      source += '\n';
      line = end + 1;
    }
    auto rendered = Agni::Doc::RenderMarkdown(source);
    if (rendered.m_Error) {
      return "<pre class=\"raw\">" + Escape(text) + "</pre>\n";
    }
    // Swap markers back by context: in text -> the anchor; inside a tag (a
    // Markdown link target such as `[text]({@link Point})`) -> the bare URL,
    // never markup in an attribute.
    const auto& html = rendered.m_Html;
    std::string out;
    bool in_tag = false;
    for (size_t at = 0; at < html.size();) {
      if (html.compare(at, marker.size(), marker) == 0) {
        size_t digits = at + marker.size(), end = digits;
        while (end < html.size() &&
               std::isdigit(static_cast<unsigned char>(html[end]))) {
          ++end;
        }
        if (end > digits && end < html.size() && html[end] == 'Z') {
          size_t i = 0;
          const char* begin = html.data() + digits;
          const char* stop = html.data() + end;
          const auto [ptr, ec] = std::from_chars(begin, stop, i);
          if (ec == std::errc{} && ptr == stop && i < anchors.size()) {
            if (in_tag && out.ends_with('#')) {
              out.pop_back();
            }
            out += !in_tag ? anchors[i] : urls[i].empty() ? "#" : urls[i];
            at = end + 1;
            continue;
          }
        }
      }
      in_tag = html[at] == '<' ? true : html[at] == '>' ? false : in_tag;
      out += html[at++];
    }
    return RenameHeadings(std::move(out), page_path);
  }

  // One-paragraph text (tag text, summaries) without the `<p>` wrapper.
  std::string InlineText(std::string_view text, const Block& block,
                         std::string_view page_path) const {
    auto out = Body(text, block, page_path);
    while (out.ends_with('\n')) {
      out.pop_back();
    }
    if (out.starts_with("<p>") && out.ends_with("</p>") &&
        out.find("<p>", 3) == std::string::npos) {
      out = out.substr(3, out.size() - 7);
    }
    return out;
  }

  std::string Tags(const Block& block, std::string_view page_path) const {
    static const std::vector<std::pair<std::string_view, std::string_view>>
        kSections = {{"param", "Parameters"}, {"returns", "Returns"},
                     {"fails", "Fails"},      {"panics", "Panics"},
                     {"see", "See also"},     {"since", "Since"}};
    std::string out;
    for (const auto& [name, title] : kSections) {
      std::string rows;
      for (const auto& tag : block.tags) {
        if (tag.name != name) {
          continue;
        }
        if (name == "see") {
          std::string target;
          for (const auto& link : block.links) {
            if (link.path == tag.argument && !link.target.empty()) {
              target = Href(link.target, page_path);
            }
          }
          bool url = tag.argument.find("://") != std::string::npos;
          std::string shown = "<code>" + Escape(tag.argument) + "</code>";
          if (url && (tag.argument.starts_with("http://") ||
                      tag.argument.starts_with("https://"))) {
            target = tag.argument;
          }
          rows += "<li>" +
                  (target.empty() ? shown
                                  : "<a href=\"" + Escape(target) + "\">" +
                                        shown + "</a>") +
                  (tag.text.empty()
                       ? ""
                       : " " + InlineText(tag.text, block, page_path)) +
                  "</li>";
        } else {
          auto text = tag.argument.empty() ? tag.text
                      : tag.text.empty()   ? tag.argument
                                           : tag.argument + " " + tag.text;
          std::string lead =
              name == "param" || (name == "fails" && !tag.argument.empty())
                  ? "<code>" + Escape(tag.argument) + "</code> "
                  : "";
          std::string rest = lead.empty() ? text : tag.text;
          rows += "<li>" + lead + InlineText(rest, block, page_path) + "</li>";
        }
      }
      if (!rows.empty()) {
        out += "<h4>" + std::string(title) + "</h4><ul>" + rows + "</ul>\n";
      }
    }
    return out;
  }

  static std::string Badges(const Item& item) {
    std::string out =
        item.is_public ? "" : "<span class=\"badge\">private</span>";
    for (const auto& target : item.targets) {
      auto open = target.find("(\"");
      auto shown = open != std::string::npos && target.ends_with("\")")
                       ? target.substr(open + 2, target.size() - open - 4)
                       : target;
      out += "<span class=\"badge\">" + Escape(shown) + "</span>";
    }
    for (const auto& tag : item.block.tags) {
      if (tag.name == "deprecated") {
        out += "<span class=\"badge deprecated\">deprecated</span>";
        break;
      }
    }
    return out;
  }

  // Signature with each known type name linked (same module first, else a
  // unique name).
  std::string Signature(const Item& item, std::string_view module,
                        std::string_view page_path) const {
    const auto& text = item.signature;
    std::string out;
    auto word = [](char c) {
      return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
    };
    for (size_t at = 0; at < text.size();) {
      if (!word(text[at]) ||
          std::isdigit(static_cast<unsigned char>(text[at]))) {
        out += Escape(text.substr(at, 1));
        ++at;
        continue;
      }
      size_t end = at;
      while (
          end < text.size() &&
          (word(text[end]) || (text.compare(end, 2, "::") == 0 &&
                               end + 2 < text.size() && word(text[end + 2])))) {
        end += text.compare(end, 2, "::") == 0 ? 2 : 1;
      }
      auto token = text.substr(at, end - at);
      std::string id, local = std::string(module) + "::" + std::string(token);
      if (type_ids_.contains(local)) {
        id = local;
      } else if (type_ids_.contains(token)) {
        id = token;
      } else if (auto found = types_by_name_.find(token);
                 found != types_by_name_.end() && found->second.size() == 1) {
        id = found->second[0];
      }
      if (!id.empty() && id != item.id) {
        out += "<a href=\"" + Escape(Href(id, page_path)) + "\">" +
               Escape(token) + "</a>";
      } else {
        out += Escape(token);
      }
      at = end;
    }
    return out;
  }

  std::string SourceLink(const Item& item, std::string_view page_path) {
    if (!sources_.contains(item.file)) {
      return "";
    }
    auto source = source_pages_.find(item.file);
    if (source == source_pages_.end()) {
      return "";
    }
    used_files_[item.file] = true;
    return "<a class=\"src-link\" href=\"" + Up(page_path) +
           Escape(source->second) + "#L" + std::to_string(item.line) +
           "\">source</a>";
  }

  static std::string ContractHtml(const Item& item) {
    if (!item.contract) {
      return "";
    }
    const auto& c = *item.contract;
    return "<div class=\"contract-card\"><span "
           "class=\"contract-label\">Contract</span>"
           "<span class=\"contract-pill\">alloc: " +
           Escape(c.alloc) +
           "</span><span class=\"contract-pill\">panics: " + Escape(c.panics) +
           "</span><span class=\"contract-pill\">blocks: " + Escape(c.blocks) +
           "</span><span class=\"contract-pill\">thread: " + Escape(c.thread) +
           "</span></div>";
  }

  std::string Detail(const Item& item, std::string_view anchor,
                     std::string_view module, std::string_view page_path) {
    return "<section class=\"item\" id=\"" + Escape(anchor) + "\">" +
           SourceLink(item, page_path) + "<pre class=\"sig\"><code>" +
           Signature(item, module, page_path) + "</code></pre>" + Badges(item) +
           ContractHtml(item) + Body(item.block.doc, item.block, page_path) +
           Tags(item.block, page_path) + "</section>\n";
  }

  std::string Table(const std::vector<const Item*>& items,
                    std::string_view title, std::string_view page_path) const {
    if (items.empty()) {
      return "";
    }
    std::string out = "<h2>" + std::string(title) + "</h2><table>";
    for (const auto* item : items) {
      auto name = item->name.substr(item->name.find('.') + 1);
      out += "<tr><td><a href=\"" + Escape(Href(item->id, page_path)) +
             "\"><code>" + Escape(name) + "</code></a>" + Badges(*item) +
             "</td><td>" +
             InlineText(item->block.summary, item->block, page_path) +
             "</td></tr>";
    }
    return out + "</table>\n";
  }

  struct Entry {
    std::string path, kind, summary;
  };
  // Every module + item, sorted by path (the JSON `index[]` order); summary =
  // plain text (plain_text: `{@link X}` -> X, code spans -> their text,
  // emphasis marks dropped).
  std::vector<Entry> Entries() const {
    std::vector<Entry> out;
    for (const auto& module : modules_) {
      out.push_back({module.path, "module", PlainText(module.block.summary)});
      for (const auto& item : module.items) {
        out.push_back({item.id, item.kind, PlainText(item.block.summary)});
      }
    }
    std::stable_sort(
        out.begin(), out.end(),
        [](const Entry& a, const Entry& b) { return a.path < b.path; });
    return out;
  }

  std::string AllPage() const {
    BeginPage("all.html");
    std::string out = "<h1>All items</h1><table>";
    for (const auto& entry : Entries()) {
      out += "<tr><td><a href=\"" + Escape(Href(entry.path, "all.html")) +
             "\"><code>" + Escape(entry.path) +
             "</code></a></td><td class=\"muted\">" + Escape(entry.kind) +
             "</td><td>" + Escape(entry.summary) + "</td></tr>";
    }
    return Page("All items", "all.html", "", out + "</table>\n");
  }

  // `[path, kind, summary, url]` rows (history.md#crux-doc "HTML site"); url
  // relative to the root. A path without a page is left out (an empty url would
  // link to the site root).
  std::string SearchIndex() const {
    std::string out = "window.CRUX_SEARCH = [\n";
    for (const auto& entry : Entries()) {
      auto url = urls_.find(entry.path);
      if (url == urls_.end() || url->second.empty()) {
        continue;
      }
      out += "[" + Agni::Support::JsonString(entry.path) + "," +
             Agni::Support::JsonString(entry.kind) + "," +
             Agni::Support::JsonString(entry.summary) + "," +
             Agni::Support::JsonString(url->second) + "],\n";
    }
    return out + "];\n";
  }

  std::string Index() const {
    BeginPage("index.html");
    std::string body_html =
        "<h1>" + Escape(package_) +
        (version_.empty()
             ? ""
             : " <span class=\"muted\">" + Escape(version_) + "</span>") +
        "</h1>\n";
    if (!modules_.empty()) {
      body_html += Body(modules_[0].block.doc, modules_[0].block, "index.html");
    }
    body_html += "<h2>Modules</h2><table>";
    for (const auto& module : modules_) {
      body_html +=
          "<tr><td><a href=\"" + Escape(urls_.at(module.path)) + "\"><code>" +
          Escape(module.path) + "</code></a></td><td>" +
          InlineText(module.block.summary, module.block, "index.html") +
          "</td></tr>";
    }
    body_html += "</table>\n";
    return Page(package_, "index.html", "", body_html);
  }

  std::string ModulePage(const ModuleDoc& module) {
    const auto& path = urls_.at(module.path);
    BeginPage(path);
    std::string out =
        "<h1>module <code>" + Escape(module.path) + "</code></h1>\n" +
        Body(module.block.doc, module.block, path) + Tags(module.block, path);
    static const std::vector<std::pair<std::string_view, std::string_view>>
        kInds = {{"struct", "Structs"},       {"enum", "Enums"},
                 {"interface", "Interfaces"}, {"fn", "Functions"},
                 {"const", "Constants"},      {"type", "Type aliases"},
                 {"global", "Globals"}};
    for (const auto& [kind, title] : kInds) {
      std::vector<const Item*> rows;
      for (const auto& item : module.items) {
        if (item.kind == kind) {
          rows.push_back(&item);
        }
      }
      out += Table(rows, title, path);
    }
    for (const auto& item : module.items) {
      auto dot = item.name.find('.');
      if (dot == std::string::npos
              ? !IsType(item.kind)
              : !OwnedByType(module, item)) {  // e.g. alias methods
        out += Detail(item, AnchorOf(item.id), module.path, path);
      }
    }
    return Page("module " + module.path, path, "", out);
  }

  std::string TypePageHtml(const ModuleDoc& module, const Item& type,
                           const std::string& path) {
    BeginPage(path);
    std::string out = "<h1>" + Escape(type.kind) + " <code>" + Escape(type.id) +
                      "</code>" + Badges(type) + "</h1>\n" +
                      SourceLink(type, path) + "<pre class=\"sig\"><code>" +
                      Signature(type, module.path, path) + "</code></pre>" +
                      Body(type.block.doc, type.block, path) +
                      Tags(type.block, path);
    std::vector<const Item*> fields, variants, methods;
    std::string prefix = type.name + ".";
    for (const auto& item : module.items) {
      if (item.name.starts_with(prefix)) {
        (item.kind == "field"     ? fields
         : item.kind == "variant" ? variants
                                  : methods)
            .push_back(&item);
      }
    }
    out += Table(fields, "Fields", path) + Table(variants, "Variants", path) +
           Table(methods, "Methods", path);
    for (const auto* list : {&fields, &variants, &methods}) {
      for (const auto* item : *list) {
        out += Detail(*item, AnchorOf(item->id), module.path, path);
      }
    }
    return Page(type.kind + " " + type.id, path, module.path, out);
  }

  std::string SourcePage(const std::string& file, std::string_view text,
                         const std::string& path) const {
    std::string out =
        "<h1><code>" + Escape(file) + "</code></h1>\n<pre class=\"source\">";
    size_t number = 1;
    for (size_t line = 0; line <= text.size(); ++number) {
      size_t end = std::min(text.find('\n', line), text.size());
      if (line == text.size() && line != 0) {
        break;
      }
      auto row = text.substr(line, end - line);
      if (row.ends_with('\r')) {
        row.remove_suffix(1);
      }
      auto n = std::to_string(number);
      out += "<span id=\"L";
      out += n;
      out += "\"><a class=\"n\" href=\"#L";
      out += n;
      out += "\">";
      out += n;
      out += "</a>";
      out += Escape(row);
      out += "</span>";
      line = end + 1;
    }
    return Page(file, path, "", out + "</pre>\n");
  }
};

}  // namespace

std::string DedupeHeadingIds(std::string html,
                             const std::set<std::string, std::less<>>& items,
                             std::set<std::string, std::less<>>& used) {
  std::set<std::string, std::less<>> ids;
  for (size_t at = 0; (at = html.find("<h", at)) != std::string::npos; ++at) {
    if (at + 8 < html.size() && html.compare(at + 3, 5, " id=\"") == 0) {
      ids.insert(html.substr(at + 8, html.find('"', at + 8) - at - 8));
    }
  }
  std::set<std::string, std::less<>> finals;
  for (const auto& id : std::set<std::string, std::less<>>(ids)) {
    const bool item = items.contains(id);
    if (!item && !used.contains(id)) {
      finals.insert(id);
      continue;
    }
    const std::string base = item ? "doc-" + id : id;
    std::string fresh = base;
    for (int n = 2; ids.contains(fresh) || items.contains(fresh) ||
                    used.contains(fresh) || finals.contains(fresh);
         ++n) {
      fresh = base + "-" + std::to_string(n);
    }
    finals.insert(fresh);
    ids.insert(fresh);
    const std::string from = "id=\"" + id + "\"", to = "id=\"" + fresh + "\"";
    for (size_t at = 0; (at = html.find(from, at)) != std::string::npos;
         at += to.size()) {
      html.replace(at, from.size(), to);
    }
  }
  used.insert(finals.begin(), finals.end());
  return html;
}

std::string ModuleStem(std::string_view module_id) {
  std::string out;
  for (size_t at = 0; at < module_id.size(); ++at) {
    if (module_id.compare(at, 2, "::") == 0) {
      out += '.';
      ++at;
    } else {
      out += module_id[at];
    }
  }
  return out;
}

Site RenderSite(std::string_view doc_json, const SourceTexts& sources) {
  Site site;
  Agni::Protocol::JsonLimits limits;
  limits.m_MaxArray = limits.m_MaxNodes = size_t{1} << 26;
  limits.m_MaxString = size_t{1} << 28;
  auto parsed = Agni::Protocol::TryParseJson(doc_json, limits);
  if (!parsed.m_Value) {
    site.error = "malformed doc JSON: " + parsed.m_Error;
    return site;
  }
  auto& root = *parsed.m_Value;
  std::string package = "docs", version;
  if (const auto* info = root.Get("package"); info && info->StringAt("name")) {
    package = *info->StringAt("name");
  }
  if (const auto* info = root.Get("package");
      info && info->StringAt("version")) {
    version = *info->StringAt("version");
  }
  std::vector<ModuleDoc> modules;
  std::set<std::string, std::less<>> ids;
  if (const auto* list = root.Get("modules"); list && list->IsArray()) {
    for (const auto& entry : list->Items()) {
      ModuleDoc module{Str(entry, "path"), ReadBlock(entry), {}};
      if (const auto* items = entry.Get("items"); items && items->IsArray()) {
        for (const auto& value : items->Items()) {
          Item item{Str(value, "id"),
                    Str(value, "kind"),
                    Str(value, "name"),
                    Str(value, "signature"),
                    Str(value, "file"),
                    Str(value, "visibility") == "pub",
                    {},
                    value.IntegerAt("line").value_or(0),
                    ReadBlock(value),
                    std::nullopt};
          if (const auto* contract = value.Get("contract");
              contract && contract->IsObject()) {
            item.contract = ContractInfo{
                Str(*contract, "alloc"), Str(*contract, "panics"),
                Str(*contract, "blocks"), Str(*contract, "thread")};
          }
          if (const auto* targets = value.Get("targets");
              targets && targets->IsArray()) {
            for (const auto& target : targets->Items()) {
              if (target.IsString()) {
                item.targets.push_back(target.Text());
              }
            }
          }
          // Type pages are keyed `module::Type`: any other id would leave the
          // page unnamed, so the JSON is refused, never rendered half-way.
          if (IsType(item.kind) &&
              (item.name.find('.') != std::string::npos ||
               item.id != module.path + "::" + item.name)) {
            site.error = "malformed doc JSON: type id `" + item.id +
                         "` is not `" + module.path + "::" + item.name + "`";
            return site;
          }
          // Members are `module::Type.member`; ids are unique (a link target
          // and a page url per id: the last of a duplicate would silently
          // win).
          if (item.name.find('.') != std::string::npos &&
              item.id != module.path + "::" + item.name) {
            site.error = "malformed doc JSON: member id `" + item.id +
                         "` is not `" + module.path + "::" + item.name + "`";
            return site;
          }
          if (!ids.insert(item.id).second) {
            site.error = "malformed doc JSON: duplicate id `" + item.id + "`";
            return site;
          }
          module.items.push_back(std::move(item));
        }
      }
      modules.push_back(std::move(module));
    }
  }
  site.pages = Renderer(std::move(package), std::move(version),
                        std::move(modules), sources)
                   .Run();
  return site;
}

}  // namespace Agni::doc
