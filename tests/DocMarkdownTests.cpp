// crux doc step 5 (docs/history.md#crux-doc "Steps", D307): src/doc/markdown.cc renders every
// shared vector exactly like scripts/build_manual.py (tests/test_manual_site.py runs the same
// file). Usage: agni-doc-markdown-tests <tests/doc/markdown_cases.json>
#include "doc/Html.hpp"
#include "doc/markdown/Markdown.hpp"
#include "protocol/Json.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace
{

auto IsSafeSiteSegment(std::string_view segment) -> bool
{
    if (segment.empty() || segment == "." || segment == ".." || segment.front() == '.')
    {
        return false;
    }
    return std::all_of(segment.begin(), segment.end(),
                       [](char ch)
                       {
                           const auto k_Byte = static_cast<unsigned char>(ch);
                           return std::isalnum(k_Byte) != 0 || ch == '.' || ch == '-' || ch == '_';
                       });
}

auto IsSafeSitePagePath(std::string_view path) -> bool
{
    if (path.empty() || path.front() == '/' || path.back() == '/' ||
        path.find_first_of("\\:") != std::string_view::npos)
    {
        return false;
    }
    std::vector<std::string_view> parts;
    size_t start = 0;
    while (start < path.size())
    {
        const size_t k_Slash = path.find('/', start);
        const std::string_view k_Part =
            k_Slash == std::string_view::npos ? path.substr(start) : path.substr(start, k_Slash - start);
        if (!IsSafeSiteSegment(k_Part))
        {
            return false;
        }
        parts.push_back(k_Part);
        if (k_Slash == std::string_view::npos)
        {
            break;
        }
        start = k_Slash + 1;
    }
    if (parts.empty())
    {
        return false;
    }
    if (parts.size() == 1)
    {
        const std::string_view k_File = parts[0];
        return k_File == "index.html" || k_File == "all.html" || k_File == "search-index.js" || k_File == "search.js";
    }
    const std::string_view k_Dir = parts[0];
    if (k_Dir == "m" || k_Dir == "t")
    {
        return parts.size() == 2;
    }
    if (k_Dir == "src")
    {
        return parts.size() >= 2;
    }
    return false;
}

// NOLINTNEXTLINE(misc-const-correctness) -- mirrors main(int, char**) argv pointer type
auto Run(int argc, char** argv) -> int
{
    if (argc != 2)
    {
        std::fprintf(stderr, "usage: agni-doc-markdown-tests <markdown_cases.json>\n");
        return 2;
    }
    const std::ifstream k_In(argv[1], std::ios::binary);
    if (!k_In)
    {
        std::fprintf(stderr, "cannot open %s\n", argv[1]);
        return 2;
    }
    std::stringstream text;
    text << k_In.rdbuf();
    auto dataOutcome = Agni::Protocol::TryParseJson(text.str());
    if (!dataOutcome.m_Value)
    {
        std::fprintf(stderr, "agni-doc-markdown-tests: %s\n", dataOutcome.m_Error.c_str());
        return 2;
    }
    const auto& data = *dataOutcome.m_Value;
    Agni::Doc::MarkdownOptions options;
    for (const auto& name : data.Get("known")->Items())
    {
        options.m_Known.insert(name.Text());
    }
    int failures = 0;
    int cases = 0;
    for (const auto& item : data.Get("cases")->Items())
    {
        ++cases;
        const auto& name = *item.StringAt("name");
        auto result = Agni::Doc::RenderMarkdown(*item.StringAt("markdown"), options);
        if (const auto* error = item.StringAt("error"))
        {
            if (result.m_Error != *error)
            {
                ++failures;
                std::fprintf(stderr, "%s: want error '%s', got '%s'\n", name.c_str(), error->c_str(),
                             result.m_Error ? result.m_Error->c_str() : result.m_Html.c_str());
            }
        }
        else if (result.m_Error || result.m_Html != *item.StringAt("html"))
        {
            ++failures;
            std::fprintf(stderr, "%s:\n  want %s\n  got  %s\n", name.c_str(), item.StringAt("html")->c_str(),
                         result.m_Error ? result.m_Error->c_str() : result.m_Html.c_str());
        }
    }
    // The manual's page rule: exactly one `#` title, else an error at line 1.
    options.m_RequireTitle = true;
    const auto k_Untitled = Agni::Doc::RenderMarkdown("text\n", options);
    const auto k_Titled = Agni::Doc::RenderMarkdown("# T *x*\n", options);
    if (k_Untitled.m_Error != "1: no `#` title" || k_Titled.m_Error || k_Titled.m_Title != "T x")
    {
        ++failures;
        std::fprintf(stderr, "require_title: wrong result\n");
    }
    // Malformed doc JSON: a type id that is not `module::Name` is a clean error, never a throw;
    // a well-formed one renders and its search index has no row without a page.
    const std::string k_Bad = R"({"modules":[{"path":"m","items":[{"id":"x","kind":"struct","name":"P"}]}]})";
    const std::string k_Good = R"({"modules":[{"path":"m","items":[{"id":"m::P","kind":"struct","name":"P"}]}]})";
    const auto k_Refused = Agni::Doc::RenderSite(k_Bad, {});
    const auto k_Rendered = Agni::Doc::RenderSite(k_Good, {});
    bool emptyUrl = false;
    for (const auto& page : k_Rendered.m_Pages)
    {
        emptyUrl = emptyUrl || (page.m_Path == "search-index.js" && page.m_Html.find(",\"\"],") != std::string::npos);
    }
    if (k_Refused.m_Error != "malformed doc JSON: type id `x` is not `m::P`" || k_Rendered.m_Error || emptyUrl)
    {
        ++failures;
        std::fprintf(stderr, "render_site malformed JSON: wrong result\n");
    }
    // Phase end security review: unclosed `*` / `**` openers rescanned to the end of the
    // paragraph (quadratic; 300k openers ran for minutes on old code, here linear).
    std::string stars;
    for (int i = 0; i < 300000; ++i)
    {
        stars += "*a **b ";
    }
    const auto k_Flat = Agni::Doc::RenderMarkdown(stars + "\n");
    if (k_Flat.m_Error || k_Flat.m_Html.find("<em>") != std::string::npos ||
        k_Flat.m_Html.find("<strong>") != std::string::npos)
    {
        ++failures;
        std::fprintf(stderr, "unclosed emphasis: wrong result\n");
    }
    // C nits 1: `[` runs with no `]`, and `[a](bb[a](bb...` with no `)`, rescanned to the end of
    // the text per `[` (quadratic; ~10 s per 100k on old code, here linear and ms).
    for (const char* unit : {"[", "[a](bb", "[a]"})
    {
        std::string brackets;
        for (int i = 0; i < 300000; ++i)
        {
            brackets += unit;
        }
        const auto k_Start = std::chrono::steady_clock::now();
        const auto k_Result = Agni::Doc::RenderMarkdown(brackets + "\n");
        const auto k_Seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - k_Start).count();
        if (k_Result.m_Error || k_Result.m_Html.find("<a ") != std::string::npos || k_Seconds > 5.0)
        {
            ++failures;
            std::fprintf(stderr, "unclosed link '%s': wrong result or %.1f s\n", unit, k_Seconds);
        }
    }
    // Pure path-unit checks for full emitted relative site paths (directory + file).
    for (const char* validPath : {"index.html", "all.html", "search-index.js", "search.js", "m/foo.html", "t/m.P.html",
                                  "src/main.agni.html", "src/nested/dir/mod.agni.html"})
    {
        if (!IsSafeSitePagePath(validPath))
        {
            ++failures;
            std::fprintf(stderr, "page path check rejected valid path '%s'\n", validPath);
        }
    }
    for (const char* invalidPath : {"",
                                    "/index.html",
                                    "/m/foo.html",
                                    "C:/evil.html",
                                    "..\\x.html",
                                    "../x.html",
                                    "m/../evil.html",
                                    "m/./evil.html",
                                    "m/.hidden.html",
                                    ".hidden/page.html",
                                    "../m/foo.html",
                                    "evil/page.html",
                                    "m/sub/page.html",
                                    "m//page.html",
                                    "m/",
                                    "src/a/../../b.html",
                                    "src/./a.html",
                                    "m/a\\b.html",
                                    "m/a:b.html",
                                    "other.html"})
    {
        if (IsSafeSitePagePath(invalidPath))
        {
            ++failures;
            std::fprintf(stderr, "page path check accepted unsafe path '%s'\n", invalidPath);
        }
    }
    // Crafted names in doc JSON never make a page path that leaves the site directory.
    const std::string k_Crafted =
        R"({"modules":[{"path":"..\\..\\x","items":[{"id":"..\\..\\x::P/Q:R","kind":"struct",)"
        R"("name":"P/Q:R"}]},{"path":"C:/evil","items":[]},{"path":"..","items":[]}]})";
    const auto k_Hostile = Agni::Doc::RenderSite(k_Crafted, {});
    bool escaped = static_cast<bool>(k_Hostile.m_Error);
    size_t moduleOrTypePages = 0;
    for (const auto& page : k_Hostile.m_Pages)
    {
        if (!IsSafeSitePagePath(page.m_Path))
        {
            escaped = true;
            std::fprintf(stderr, "crafted page stems: unsafe path '%s'\n", page.m_Path.c_str());
        }
        if (page.m_Path.starts_with("m/") || page.m_Path.starts_with("t/"))
        {
            ++moduleOrTypePages;
        }
    }
    if (escaped || k_Hostile.m_Pages.empty() || moduleOrTypePages < 4)
    {
        ++failures;
        std::fprintf(stderr, "crafted page stems: a page path leaves the site\n");
    }
    // C nits 1: Windows device names are no page stems (`m/con.html` is not a file there).
    const std::string k_Devices =
        R"({"modules":[{"path":"con","items":[{"id":"con::P","kind":"struct","name":"P"}]},)"
        R"({"path":"NUL","items":[]},{"path":"com1","items":[]},{"path":"lpt9","items":[]},)"
        R"({"path":"aux","items":[]},{"path":"app::con","items":[]},{"path":"com0","items":[]}]})";
    const auto k_Named = Agni::Doc::RenderSite(k_Devices, {});
    bool devicePage = static_cast<bool>(k_Named.m_Error);
    bool renamed = false;
    for (const auto& page : k_Named.m_Pages)
    {
        const auto k_File = page.m_Path.substr(page.m_Path.rfind('/') + 1);
        auto base = k_File.substr(0, k_File.find('.'));
        for (auto& c : base)
        {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        devicePage = devicePage || base == "con" || base == "nul" || base == "com1" || base == "lpt9" || base == "aux";
        renamed = renamed || page.m_Path == "m/_con.html";
    }
    if (devicePage || !renamed)
    {
        ++failures;
        std::fprintf(stderr, "device page stems: a page file is a Windows device name\n");
    }
    // D351: type names differing only in non-ASCII case (`Äb` / `äb`) get page paths that stay
    // apart on case-insensitive file systems: non-ASCII bytes become `_`, the fold then clashes.
    const std::string k_UnicodeCase = R"({"modules":[{"path":"m","items":[{"id":"m::Äb","kind":"struct","name":"Äb"},)"
                                      R"({"id":"m::äb","kind":"struct","name":"äb"}]}]})";
    const auto k_Folded = Agni::Doc::RenderSite(k_UnicodeCase, {});
    std::set<std::string> typePages;
    for (const auto& page : k_Folded.m_Pages)
    {
        if (page.m_Path.starts_with("t/"))
        {
            auto lower = page.m_Path;
            for (auto& c : lower)
            {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            const bool k_Ascii = std::all_of(page.m_Path.begin(), page.m_Path.end(),
                                             [](char c)
                                             {
                                                 return static_cast<unsigned char>(c) < 0x80;
                                             });
            typePages.insert(k_Ascii ? lower : "non-ascii:" + page.m_Path);
        }
    }
    if (k_Folded.m_Error || typePages != std::set<std::string>{"t/m.__b.html", "t/m.__b-2.html"})
    {
        ++failures;
        std::fprintf(stderr, "unicode case stems: type pages clash or keep non-ASCII bytes\n");
        for (const auto& path : typePages)
        {
            std::fprintf(stderr, "  %s\n", path.c_str());
        }
    }
    // C nits 1: duplicate ids and member ids that are not `module::Owner.member` are refused.
    const std::string k_Twice = R"({"modules":[{"path":"m","items":[{"id":"m::f","kind":"fn","name":"f"},)"
                                R"({"id":"m::f","kind":"fn","name":"f"}]}]})";
    const std::string k_Foreign = R"({"modules":[{"path":"m","items":[{"id":"m::P","kind":"struct","name":"P"},)"
                                  R"({"id":"m::Q.x","kind":"field","name":"P.x"}]}]})";
    const std::string k_Members = R"({"modules":[{"path":"m","items":[{"id":"m::P","kind":"struct","name":"P"},)"
                                  R"({"id":"m::P.x","kind":"field","name":"P.x"}]}]})";
    if (Agni::Doc::RenderSite(k_Twice, {}).m_Error != "malformed doc JSON: duplicate id `m::f`" ||
        Agni::Doc::RenderSite(k_Foreign, {}).m_Error != "malformed doc JSON: member id `m::Q.x` is not `m::P.x`" ||
        Agni::Doc::RenderSite(k_Members, {}).m_Error)
    {
        ++failures;
        std::fprintf(stderr, "render_site ids: duplicate / foreign member id not refused\n");
    }
    // C nits 2: anchors are unique per page. An alias method `A.get` beside a free `get` takes
    // `#A.get`; a doc heading `## get` that equals an item anchor becomes `doc-get`. C nits 3: a
    // `](#get)` link stays on the item (was rewritten to the heading).
    const std::string k_Anchors =
        R"({"modules":[{"path":"m","items":[{"id":"m::A","kind":"type","name":"A"},)"
        R"({"id":"m::A.get","kind":"fn","name":"A.get"},{"id":"m::get","kind":"fn","name":"get"},)"
        R"({"id":"m::f","kind":"fn","name":"f","doc":"## get\n\nSee [it](#get).","summary":"f"}]}]})";
    const auto k_Anchored = Agni::Doc::RenderSite(k_Anchors, {});
    std::string moduleHtml;
    for (const auto& page : k_Anchored.m_Pages)
    {
        if (page.m_Path == "m/m.html")
        {
            moduleHtml = page.m_Html;
        }
    }
    const auto k_Count = [](const std::string& html, const std::string& needle)
    {
        size_t n = 0;
        for (size_t at = html.find(needle); at != std::string::npos; at = html.find(needle, at + 1))
        {
            ++n;
        }
        return n;
    };
    if (k_Anchored.m_Error || k_Count(moduleHtml, "id=\"get\"") != 1 || k_Count(moduleHtml, "id=\"A.get\"") != 1 ||
        k_Count(moduleHtml, "<h2 id=\"doc-get\">") != 1 || k_Count(moduleHtml, "href=\"#doc-get\"") != 0 ||
        k_Count(moduleHtml, "<a href=\"#get\">it</a>") != 1 || k_Count(moduleHtml, "<h2 id=\"get\">") != 0)
    {
        ++failures;
        std::fprintf(stderr, "anchors: clash not disambiguated\n%s\n", moduleHtml.c_str());
    }
    // D350: one heading id in two bodies on one page: the later body's takes `-2`.
    const std::string k_TwinHeadings =
        R"({"modules":[{"path":"m","items":[)"
        R"({"id":"m::f","kind":"fn","name":"f","doc":"## notes\n\nF.","summary":"f"},)"
        R"({"id":"m::g","kind":"fn","name":"g","doc":"## notes\n\nG.","summary":"g"}]}]})";
    const auto k_Twins = Agni::Doc::RenderSite(k_TwinHeadings, {});
    std::string twinsHtml;
    for (const auto& page : k_Twins.m_Pages)
    {
        if (page.m_Path == "m/m.html")
        {
            twinsHtml = page.m_Html;
        }
    }
    if (k_Twins.m_Error || k_Count(twinsHtml, "<h2 id=\"notes\">") != 1 ||
        k_Count(twinsHtml, "<h2 id=\"notes-2\">") != 1)
    {
        ++failures;
        std::fprintf(stderr, "anchors: heading id repeated across bodies\n%s\n", twinsHtml.c_str());
    }
    // D352: heading-id dedupe state is the caller's per page: a fresh page renders a body the
    // same way twice; only a shared set (one page) makes the second body's id `-2`.
    {
        const std::set<std::string, std::less<>> k_Items = {"get"};
        const std::string k_Body = "<h2 id=\"notes\">N</h2><h2 id=\"get\">G</h2>";
        std::set<std::string, std::less<>> firstPage;
        std::set<std::string, std::less<>> secondPage;
        const auto k_First = Agni::Doc::DedupeHeadingIds(k_Body, k_Items, firstPage);
        const auto k_Again = Agni::Doc::DedupeHeadingIds(k_Body, k_Items, secondPage);
        const auto k_Shared = Agni::Doc::DedupeHeadingIds(k_Body, k_Items, firstPage);
        if (k_First != k_Again || k_First != "<h2 id=\"notes\">N</h2><h2 id=\"doc-get\">G</h2>" ||
            k_Shared != "<h2 id=\"notes-2\">N</h2><h2 id=\"doc-get-2\">G</h2>")
        {
            ++failures;
            std::fprintf(stderr, "anchors: heading dedupe not per page\n%s\n%s\n%s\n", k_First.c_str(), k_Again.c_str(),
                         k_Shared.c_str());
        }
    }
    // CR-138: @deprecated guidance and multi-line @example tags (with fence attrs and literal
    // markup) render escaped in HTML instead of being silently dropped.
    {
        const std::string k_TagJson =
            R"({"modules":[{"path":"m","items":[)"
            R"({"id":"m::old","kind":"fn","name":"old","summary":"Old helper.",)"
            R"("tags":[{"name":"deprecated","argument":"","text":"Use `new_fn` instead of <script>alert(1)</script>."},)"
            R"({"name":"example","argument":"run expect-exit=0","text":"```agni\nfn main() {\n    let s = \"<script>x</script>\";\n}\n```"}]},)"
            R"({"id":"m::bare","kind":"fn","name":"bare","summary":"Bare deprecated.",)"
            R"("tags":[{"name":"deprecated","argument":"","text":""}]}]}]})";
        const auto k_TagSite = Agni::Doc::RenderSite(k_TagJson, {});
        std::string tagHtml;
        for (const auto& page : k_TagSite.m_Pages)
        {
            if (page.m_Path == "m/m.html")
            {
                tagHtml = page.m_Html;
            }
        }
        if (k_TagSite.m_Error || tagHtml.find("<h4>Deprecated</h4>") == std::string::npos ||
            tagHtml.find("&lt;script&gt;alert(1)&lt;/script&gt;") == std::string::npos ||
            tagHtml.find("<h4>Examples</h4>") == std::string::npos ||
            tagHtml.find("<code>run expect-exit=0</code>") == std::string::npos ||
            tagHtml.find("&lt;script&gt;x&lt;/script&gt;") == std::string::npos ||
            tagHtml.find("<script>alert") != std::string::npos || tagHtml.find("<script>x") != std::string::npos ||
            tagHtml.find("<li></li>") != std::string::npos)
        {
            ++failures;
            std::fprintf(stderr, "CR-138: deprecated/example tags dropped or unescaped\n%s\n", tagHtml.c_str());
        }
    }
    // U-016: a source file path whose emitted page equals another source file's directory prefix
    // (including case-folded orderings and nested chains) must be disambiguated.
    {
        const std::string k_TreeJson =
            R"({"modules":[{"path":"m","items":[)"
            R"({"id":"m::f1","kind":"fn","name":"f1","file":"a.agni","line":1},)"
            R"({"id":"m::f2","kind":"fn","name":"f2","file":"a.agni.html/b.agni","line":1},)"
            R"({"id":"m::f3","kind":"fn","name":"f3","file":"a.agni.html/b.agni.html/c.agni","line":1},)"
            R"({"id":"m::f4","kind":"fn","name":"f4","file":"X.agni.html/y.agni","line":1},)"
            R"({"id":"m::f5","kind":"fn","name":"f5","file":"x.agni","line":1}]}]})";
        const Agni::Doc::SourceTexts k_TreeSources = {
            {"a.agni", "fn f1() {}\n"},
            {"a.agni.html/b.agni", "fn f2() {}\n"},
            {"a.agni.html/b.agni.html/c.agni", "fn f3() {}\n"},
            {"X.agni.html/y.agni", "fn f4() {}\n"},
            {"x.agni", "fn f5() {}\n"},
        };
        const auto k_TreeSite = Agni::Doc::RenderSite(k_TreeJson, k_TreeSources);
        const auto k_Fold = [](std::string s)
        {
            for (auto& c : s)
            {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            return s;
        };
        std::vector<std::string> foldedPages;
        bool badTree = static_cast<bool>(k_TreeSite.m_Error);
        size_t srcCount = 0;
        for (const auto& page : k_TreeSite.m_Pages)
        {
            if (!IsSafeSitePagePath(page.m_Path))
            {
                badTree = true;
            }
            if (page.m_Path.starts_with("src/"))
            {
                ++srcCount;
            }
            foldedPages.push_back(k_Fold(page.m_Path));
        }
        for (size_t i = 0; i < foldedPages.size(); ++i)
        {
            for (size_t j = 0; j < foldedPages.size(); ++j)
            {
                if (i == j)
                {
                    continue;
                }
                if (foldedPages[i] == foldedPages[j] || foldedPages[j].starts_with(foldedPages[i] + "/"))
                {
                    badTree = true;
                    std::fprintf(stderr, "U-016: colliding output paths '%s' and '%s'\n", foldedPages[i].c_str(),
                                 foldedPages[j].c_str());
                }
            }
        }
        if (badTree || srcCount != 5)
        {
            ++failures;
            std::fprintf(stderr, "U-016: source page file/directory collision (srcCount=%zu)\n", srcCount);
        }
    }
    std::printf("%d failures, %d markdown cases\n", failures, cases);
    return failures ? 1 : 0;
}

} // namespace

auto main(int argc, char** argv) -> int
{
    return Run(argc, argv);
}
