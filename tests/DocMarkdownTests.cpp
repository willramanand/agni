// crux doc step 5 (docs/history.md#crux-doc "Steps", D307): src/doc/markdown.cc renders every
// shared vector exactly like scripts/build_manual.py (tests/test_manual_site.py runs the same
// file). Usage: crux-doc-markdown-tests <tests/doc/markdown_cases.json>
#include "doc/Html.hpp"
#include "doc/markdown/Markdown.hpp"
#include "protocol/Json.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <exception>
#include <fstream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>

namespace {

int run(int argc, char** argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: crux-doc-markdown-tests <markdown_cases.json>\n");
        return 2;
    }
    std::ifstream in(argv[1], std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "cannot open %s\n", argv[1]);
        return 2;
    }
    std::stringstream text;
    text << in.rdbuf();
    auto data_outcome = Agni::Protocol::TryParseJson(text.str());
    if (!data_outcome.m_Value) {
        throw std::runtime_error(data_outcome.m_Error);
    }
    auto& data = *data_outcome.m_Value;
    Agni::Doc::MarkdownOptions options;
    for (const auto& name : data.Get("known")->Items()) {
        options.m_Known.insert(name.Text());
    }
    int failures = 0, cases = 0;
    for (const auto& item : data.Get("cases")->Items()) {
        ++cases;
        const auto& name = *item.StringAt("name");
        auto result = Agni::Doc::RenderMarkdown(*item.StringAt("markdown"), options);
        if (const auto* error = item.StringAt("error")) {
            if (result.m_Error != *error) {
                ++failures;
                std::fprintf(stderr, "%s: want error '%s', got '%s'\n", name.c_str(),
                             error->c_str(),
                             result.m_Error ? result.m_Error->c_str() : result.m_Html.c_str());
            }
        } else if (result.m_Error || result.m_Html != *item.StringAt("html")) {
            ++failures;
            std::fprintf(stderr, "%s:\n  want %s\n  got  %s\n", name.c_str(),
                         item.StringAt("html")->c_str(),
                         result.m_Error ? result.m_Error->c_str() : result.m_Html.c_str());
        }
    }
    // The manual's page rule: exactly one `#` title, else an error at line 1.
    options.m_RequireTitle = true;
    auto untitled = Agni::Doc::RenderMarkdown("text\n", options);
    auto titled = Agni::Doc::RenderMarkdown("# T *x*\n", options);
    if (untitled.m_Error != "1: no `#` title" || titled.m_Error || titled.m_Title != "T x") {
        ++failures;
        std::fprintf(stderr, "require_title: wrong result\n");
    }
    // Malformed doc JSON: a type id that is not `module::Name` is a clean error, never a throw;
    // a well-formed one renders and its search index has no row without a page.
    const std::string bad =
        R"({"modules":[{"path":"m","items":[{"id":"x","kind":"struct","name":"P"}]}]})";
    const std::string good =
        R"({"modules":[{"path":"m","items":[{"id":"m::P","kind":"struct","name":"P"}]}]})";
    auto refused = Agni::Doc::RenderSite(bad, {});
    auto rendered = Agni::Doc::RenderSite(good, {});
    bool empty_url = false;
    for (const auto& page : rendered.m_Pages) {
        empty_url = empty_url || (page.m_Path == "search-index.js" &&
                                  page.m_Html.find(",\"\"],") != std::string::npos);
    }
    if (refused.m_Error != "malformed doc JSON: type id `x` is not `m::P`" || rendered.m_Error ||
        empty_url) {
        ++failures;
        std::fprintf(stderr, "render_site malformed JSON: wrong result\n");
    }
    // Phase end security review: unclosed `*` / `**` openers rescanned to the end of the
    // paragraph (quadratic; 300k openers ran for minutes on old code, here linear).
    std::string stars;
    for (int i = 0; i < 300000; ++i) {
        stars += "*a **b ";
    }
    auto flat = Agni::Doc::RenderMarkdown(stars + "\n");
    if (flat.m_Error || flat.m_Html.find("<em>") != std::string::npos ||
        flat.m_Html.find("<strong>") != std::string::npos) {
        ++failures;
        std::fprintf(stderr, "unclosed emphasis: wrong result\n");
    }
    // C nits 1: `[` runs with no `]`, and `[a](bb[a](bb...` with no `)`, rescanned to the end of
    // the text per `[` (quadratic; ~10 s per 100k on old code, here linear and ms).
    for (const char* unit : {"[", "[a](bb", "[a]"}) {
        std::string brackets;
        for (int i = 0; i < 300000; ++i) {
            brackets += unit;
        }
        const auto start = std::chrono::steady_clock::now();
        auto result = Agni::Doc::RenderMarkdown(brackets + "\n");
        const auto seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        if (result.m_Error || result.m_Html.find("<a ") != std::string::npos || seconds > 5.0) {
            ++failures;
            std::fprintf(stderr, "unclosed link '%s': wrong result or %.1f s\n", unit, seconds);
        }
    }
    // Crafted names in doc JSON never make a page path that leaves the site directory.
    const std::string crafted =
        R"({"modules":[{"path":"..\\..\\x","items":[{"id":"..\\..\\x::P/Q:R","kind":"struct",)"
        R"("name":"P/Q:R"}]},{"path":"C:/evil","items":[]},{"path":"..","items":[]}]})";
    auto hostile = Agni::Doc::RenderSite(crafted, {});
    bool escaped = static_cast<bool>(hostile.m_Error);
    for (const auto& page : hostile.m_Pages) {
        // At most `dir/file`, the file not a dot name, no separator or drive bytes in it.
        auto slash = page.m_Path.find('/');
        auto file = slash == std::string::npos ? page.m_Path : page.m_Path.substr(slash + 1);
        escaped = escaped || file.empty() || file.front() == '.' ||
                  file.find_first_of("/\\:") != std::string::npos;
    }
    if (escaped || hostile.m_Pages.empty()) {
        ++failures;
        std::fprintf(stderr, "crafted page stems: a page path leaves the site\n");
    }
    // C nits 1: Windows device names are no page stems (`m/con.html` is not a file there).
    const std::string devices =
        R"({"modules":[{"path":"con","items":[{"id":"con::P","kind":"struct","name":"P"}]},)"
        R"({"path":"NUL","items":[]},{"path":"com1","items":[]},{"path":"lpt9","items":[]},)"
        R"({"path":"aux","items":[]},{"path":"app::con","items":[]},{"path":"com0","items":[]}]})";
    auto named = Agni::Doc::RenderSite(devices, {});
    bool device_page = static_cast<bool>(named.m_Error);
    bool renamed = false;
    for (const auto& page : named.m_Pages) {
        auto file = page.m_Path.substr(page.m_Path.rfind('/') + 1);
        auto base = file.substr(0, file.find('.'));
        for (auto& c : base) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        device_page = device_page || base == "con" || base == "nul" || base == "com1" ||
                      base == "lpt9" || base == "aux";
        renamed = renamed || page.m_Path == "m/_con.html";
    }
    if (device_page || !renamed) {
        ++failures;
        std::fprintf(stderr, "device page stems: a page file is a Windows device name\n");
    }
    // D351: type names differing only in non-ASCII case (`Äb` / `äb`) get page paths that stay
    // apart on case-insensitive file systems: non-ASCII bytes become `_`, the fold then clashes.
    const std::string unicode_case =
        R"({"modules":[{"path":"m","items":[{"id":"m::Äb","kind":"struct","name":"Äb"},)"
        R"({"id":"m::äb","kind":"struct","name":"äb"}]}]})";
    auto folded = Agni::Doc::RenderSite(unicode_case, {});
    std::set<std::string> type_pages;
    for (const auto& page : folded.m_Pages) {
        if (page.m_Path.starts_with("t/")) {
            auto lower = page.m_Path;
            for (auto& c : lower) {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            bool ascii = std::all_of(page.m_Path.begin(), page.m_Path.end(),
                                     [](char c) { return static_cast<unsigned char>(c) < 0x80; });
            type_pages.insert(ascii ? lower : "non-ascii:" + page.m_Path);
        }
    }
    if (folded.m_Error || type_pages != std::set<std::string>{"t/m.__b.html", "t/m.__b-2.html"}) {
        ++failures;
        std::fprintf(stderr, "unicode case stems: type pages clash or keep non-ASCII bytes\n");
        for (const auto& path : type_pages) {
            std::fprintf(stderr, "  %s\n", path.c_str());
        }
    }
    // C nits 1: duplicate ids and member ids that are not `module::Owner.member` are refused.
    const std::string twice =
        R"({"modules":[{"path":"m","items":[{"id":"m::f","kind":"fn","name":"f"},)"
        R"({"id":"m::f","kind":"fn","name":"f"}]}]})";
    const std::string foreign =
        R"({"modules":[{"path":"m","items":[{"id":"m::P","kind":"struct","name":"P"},)"
        R"({"id":"m::Q.x","kind":"field","name":"P.x"}]}]})";
    const std::string members =
        R"({"modules":[{"path":"m","items":[{"id":"m::P","kind":"struct","name":"P"},)"
        R"({"id":"m::P.x","kind":"field","name":"P.x"}]}]})";
    if (Agni::Doc::RenderSite(twice, {}).m_Error != "malformed doc JSON: duplicate id `m::f`" ||
        Agni::Doc::RenderSite(foreign, {}).m_Error !=
            "malformed doc JSON: member id `m::Q.x` is not `m::P.x`" ||
        Agni::Doc::RenderSite(members, {}).m_Error) {
        ++failures;
        std::fprintf(stderr, "render_site ids: duplicate / foreign member id not refused\n");
    }
    // C nits 2: anchors are unique per page. An alias method `A.get` beside a free `get` takes
    // `#A.get`; a doc heading `## get` that equals an item anchor becomes `doc-get`. C nits 3: a
    // `](#get)` link stays on the item (was rewritten to the heading).
    const std::string anchors =
        R"({"modules":[{"path":"m","items":[{"id":"m::A","kind":"type","name":"A"},)"
        R"({"id":"m::A.get","kind":"fn","name":"A.get"},{"id":"m::get","kind":"fn","name":"get"},)"
        R"({"id":"m::f","kind":"fn","name":"f","doc":"## get\n\nSee [it](#get).","summary":"f"}]}]})";
    auto anchored = Agni::Doc::RenderSite(anchors, {});
    std::string module_html;
    for (const auto& page : anchored.m_Pages) {
        if (page.m_Path == "m/m.html") {
            module_html = page.m_Html;
        }
    }
    auto count = [](const std::string& html, const std::string& needle) {
        size_t n = 0;
        for (size_t at = html.find(needle); at != std::string::npos;
             at = html.find(needle, at + 1)) {
            ++n;
        }
        return n;
    };
    if (anchored.m_Error || count(module_html, "id=\"get\"") != 1 ||
        count(module_html, "id=\"A.get\"") != 1 || count(module_html, "<h2 id=\"doc-get\">") != 1 ||
        count(module_html, "href=\"#doc-get\"") != 0 ||
        count(module_html, "<a href=\"#get\">it</a>") != 1 ||
        count(module_html, "<h2 id=\"get\">") != 0) {
        ++failures;
        std::fprintf(stderr, "anchors: clash not disambiguated\n%s\n", module_html.c_str());
    }
    // D350: one heading id in two bodies on one page: the later body's takes `-2`.
    const std::string twin_headings =
        R"({"modules":[{"path":"m","items":[)"
        R"({"id":"m::f","kind":"fn","name":"f","doc":"## notes\n\nF.","summary":"f"},)"
        R"({"id":"m::g","kind":"fn","name":"g","doc":"## notes\n\nG.","summary":"g"}]}]})";
    auto twins = Agni::Doc::RenderSite(twin_headings, {});
    std::string twins_html;
    for (const auto& page : twins.m_Pages) {
        if (page.m_Path == "m/m.html") {
            twins_html = page.m_Html;
        }
    }
    if (twins.m_Error || count(twins_html, "<h2 id=\"notes\">") != 1 ||
        count(twins_html, "<h2 id=\"notes-2\">") != 1) {
        ++failures;
        std::fprintf(stderr, "anchors: heading id repeated across bodies\n%s\n",
                     twins_html.c_str());
    }
    // D352: heading-id dedupe state is the caller's per page: a fresh page renders a body the
    // same way twice; only a shared set (one page) makes the second body's id `-2`.
    {
        const std::set<std::string, std::less<>> items = {"get"};
        const std::string body = "<h2 id=\"notes\">N</h2><h2 id=\"get\">G</h2>";
        std::set<std::string, std::less<>> first_page, second_page;
        const auto first = Agni::Doc::DedupeHeadingIds(body, items, first_page);
        const auto again = Agni::Doc::DedupeHeadingIds(body, items, second_page);
        const auto shared = Agni::Doc::DedupeHeadingIds(body, items, first_page);
        if (first != again || first != "<h2 id=\"notes\">N</h2><h2 id=\"doc-get\">G</h2>" ||
            shared != "<h2 id=\"notes-2\">N</h2><h2 id=\"doc-get-2\">G</h2>") {
            ++failures;
            std::fprintf(stderr, "anchors: heading dedupe not per page\n%s\n%s\n%s\n",
                         first.c_str(), again.c_str(), shared.c_str());
        }
    }
    std::printf("%d failures, %d markdown cases\n", failures, cases);
    return failures ? 1 : 0;
}

} // namespace

// A throw (bad JSON in the cases file ...) is a clean failure, never an escaped exception
// (clang-tidy bugprone-exception-escape).
int main(int argc, char** argv) {
    try {
        return run(argc, argv);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "crux-doc-markdown-tests: %s\n", error.what());
    } catch (...) {
        std::fprintf(stderr, "crux-doc-markdown-tests: unknown exception\n");
    }
    return 2;
}
