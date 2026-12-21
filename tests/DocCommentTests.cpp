// crux doc step 1 (docs/history.md#crux-doc "Steps"): `///` blocks attach to items and split
// into body + tags. Usage: crux-doc-tests <tests/doc/basic.agni>
#include "doc/DocComment.hpp"

#include "diagnostics/Diagnostic.hpp"
#include "doc/Editor.hpp"
#include "doc/Model.hpp"
#include "lsp/Docs.hpp"
#include "model/Module.hpp"
#include "platform/Environment.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Trivia.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace
{

void Require(bool value, const std::string& message)
{
    if (!value)
    {
        std::fprintf(stderr, "Doc comment test failed: %s\n", message.c_str());
        std::fflush(stderr);
        std::exit(1);
    }
}

template <class T>
auto Named(const std::vector<T>& items, const std::string& name) -> const T&
{
    for (const auto& item : items)
    {
        if (item.m_Name == name)
        {
            return item;
        }
    }
    std::fprintf(stderr, "Doc comment test failed: no item %s\n", name.c_str());
    std::fflush(stderr);
    std::exit(1);
}

auto Slice(const Agni::Source& source, Agni::Span span) -> std::string
{
    return source.m_Text.substr(span.m_Start, span.m_End - span.m_Start);
}

void Fixture(const std::string& path)
{
    const std::ifstream k_In(path, std::ios::binary);
    Require(static_cast<bool>(k_In), "cannot open " + path);
    std::stringstream text;
    text << k_In.rdbuf();
    Agni::Source source{path, text.str(), {}};
    std::vector<Agni::Trivia> trivia;
    const auto k_Tokens = Agni::Lex(source, &trivia);
    auto module = Agni::Parse(source, k_Tokens);
    Require(source.m_Diagnostics.empty(), "fixture parses");
    auto warnings = Agni::Doc::AttachDocComments(source, k_Tokens, trivia, module);

    // Module doc: block above `module geo;`.
    const auto k_ModuleDoc = Agni::Doc::ParseDocComment(source.m_Text, module.m_Doc);
    Require(k_ModuleDoc.m_Body == "Geometry helpers. Second sentence.\n\nMore detail.", "module body");
    Require(k_ModuleDoc.m_Summary == "Geometry helpers.", "module summary");

    // Struct + field (with and without `pub`), enum + variant.
    const auto& point = Named(module.m_Structures, "Point");
    Require(Slice(source, point.m_Doc) == "/// A point on the grid.", "struct doc");
    Require(Agni::Doc::ParseDocComment(source.m_Text, Named(point.m_Fields, "x").m_Doc).m_Body ==
                "Horizontal position.",
            "pub field doc");
    Require(Named(point.m_Fields, "y").m_Doc.m_End == 0, "undocumented field has no doc");
    const auto& error = Named(module.m_Enumerations, "LoadError");
    Require(Agni::Doc::ParseDocComment(source.m_Text, error.m_Doc).m_Summary == "Why a point fails to load.",
            "enum doc");
    Require(Agni::Doc::ParseDocComment(source.m_Text, Named(error.m_Variants, "missing").m_Doc).m_Body ==
                "The file is missing.",
            "variant doc");
    Require(Named(error.m_Variants, "invalid").m_Doc.m_End == 0, "undocumented variant");

    // fn with params / returns / fails / example; a fenced `@` line stays body.
    auto scale = Agni::Doc::ParseDocComment(source.m_Text, Named(module.m_Functions, "scale").m_Doc);
    Require(scale.m_Summary == "Scales a value.", "fn summary");
    Require(scale.m_Body.find("@not_a_tag inside a fence") != std::string::npos, "fenced @ is body");
    Require(scale.m_Tags.size() == 5, "five tags");
    Require(scale.m_Tags[0].m_Name == "param" && scale.m_Tags[0].m_Argument == "value" &&
                scale.m_Tags[0].m_Text == "the input,\n  wrapped onto a second line",
            "param continues on the next line");
    Require(scale.m_Tags[1].m_Argument == "factor" && scale.m_Tags[1].m_Text == "how much", "param 2");
    Require(scale.m_Tags[2].m_Name == "returns" && scale.m_Tags[2].m_Argument.empty() &&
                scale.m_Tags[2].m_Text == "the scaled value",
            "returns");
    Require(scale.m_Tags[3].m_Name == "fails" && scale.m_Tags[3].m_Argument == "missing" &&
                scale.m_Tags[3].m_Text == "when absent",
            "fails variant");
    Require(scale.m_Tags[4].m_Name == "example" && scale.m_Tags[4].m_Argument == "run expect-exit=0" &&
                scale.m_Tags[4].m_Text == "```agni\nmodule m;\n```",
            "example attrs + fence");
    Require(Slice(source, scale.m_Tags[2].m_Span) == "@returns the scaled value", "tag span");
    Require(Named(module.m_Functions, "tail").m_Doc.m_End == 0, "blank line breaks attachment");

    // W0701: inside a body, and above a blank line.
    Require(warnings.size() == 2, "two orphan blocks, got " + std::to_string(warnings.size()));
    for (const auto& warning : warnings)
    {
        Require(warning.m_Code == "W0701", "orphan code");
    }
    Require(Slice(source, warnings[0].m_Span) == "/// orphan inside a body", "orphan 1");
    Require(Slice(source, warnings[1].m_Span) == "/// orphan above a blank line", "orphan 2");
}

void EdgeCases()
{
    // `////` is a plain comment; a plain comment between block and item breaks attachment; a block
    // at end of file is an orphan; an `@target` line belongs to the item below the block.
    Agni::Source source{"edge.agni",
                        "module m;\n//// not doc\nfn a() {}\n/// broken\n// plain\nfn b() {}\n"
                        "/// targeted\n@target::os(\"linux\")\nfn c() {}\n/// end",
                        {}};
    std::vector<Agni::Trivia> trivia;
    const auto k_Tokens = Agni::Lex(source, &trivia);
    auto module = Agni::Parse(source, k_Tokens);
    Require(source.m_Diagnostics.empty(), "edge parses");
    const auto k_Warnings = Agni::Doc::AttachDocComments(source, k_Tokens, trivia, module);
    Require(Named(module.m_Functions, "a").m_Doc.m_End == 0, "//// is not doc");
    Require(Named(module.m_Functions, "b").m_Doc.m_End == 0, "plain comment breaks attachment");
    Require(Slice(source, Named(module.m_Functions, "c").m_Doc) == "/// targeted", "@target item doc");
    Require(k_Warnings.size() == 2, "broken + end orphans");
}

void TrailingAndImport()
{
    // A `///` after code on its line documents nothing (W0701), never the next item; a block above
    // `import` is an orphan too (imports are not documented items).
    Agni::Source source{"trail.agni",
                        "module m;\n/// on import\nimport std::io;\nconst A: i32 = 1; /// the answer\n"
                        "const B: i32 = 2;\n",
                        {}};
    std::vector<Agni::Trivia> trivia;
    const auto k_Tokens = Agni::Lex(source, &trivia);
    auto module = Agni::Parse(source, k_Tokens);
    Require(source.m_Diagnostics.empty(), "trail parses");
    auto warnings = Agni::Doc::AttachDocComments(source, k_Tokens, trivia, module);
    Require(Named(module.m_Constants, "B").m_Doc.m_End == 0, "trailing /// does not document B");
    Require(warnings.size() == 2, "import + trailing orphans, got " + std::to_string(warnings.size()));
    Require(Slice(source, warnings[0].m_Span) == "/// on import", "import orphan");
    Require(Slice(source, warnings[1].m_Span) == "/// the answer", "trailing orphan");
}

auto ParseDoc(Agni::Source& source, std::vector<Agni::Diagnostic>& warnings) -> Agni::Module
{
    std::vector<Agni::Trivia> trivia;
    const auto k_Tokens = Agni::Lex(source, &trivia);
    auto module = Agni::Parse(source, k_Tokens);
    Require(source.m_Diagnostics.empty(), source.m_Path + " parses");
    warnings = Agni::Doc::AttachDocComments(source, k_Tokens, trivia, module);
    return module;
}

void CrlfAndBom()
{
    // CRLF lines: the `\r` never lands in body / tag text; blocks still attach.
    Agni::Source crlf{"crlf.agni",
                      "/// Mod doc.\r\nmodule m;\r\n/// Adds.\r\n/// More.\r\n/// @returns the sum\r\n"
                      "///   on two lines\r\nfn a() {}\r\n",
                      {}};
    std::vector<Agni::Diagnostic> warnings;
    const auto k_Module = ParseDoc(crlf, warnings);
    Require(warnings.empty(), "crlf: no orphan");
    auto fn = Agni::Doc::ParseDocComment(crlf.m_Text, Named(k_Module.m_Functions, "a").m_Doc);
    Require(fn.m_Body == "Adds.\nMore." && fn.m_Summary == "Adds.", "crlf body: " + fn.m_Body);
    Require(fn.m_Tags.size() == 1 && fn.m_Tags[0].m_Text == "the sum\n  on two lines", "crlf tag text");
    Require(Agni::Doc::ParseDocComment(crlf.m_Text, k_Module.m_Doc).m_Body == "Mod doc.", "crlf module");

    // A UTF-8 BOM before a `///` on the first line: the line still starts the block, so the
    // module doc attaches (it used to be an orphan: the BOM bytes counted as code before it).
    Agni::Source bom{"bom.agni", "\xEF\xBB\xBF/// Mod doc.\nmodule m;\n", {}};
    const auto k_BomModule = ParseDoc(bom, warnings);
    Require(warnings.empty(), "bom: module doc is no orphan");
    Require(Agni::Doc::ParseDocComment(bom.m_Text, k_BomModule.m_Doc).m_Body == "Mod doc.", "bom doc");
}

void IndentedFence()
{
    // An `@` line inside an indented fence (`///   ```agni`) is body, not a tag; the example
    // fence is found through the indent too.
    Agni::Source source{"fence.agni",
                        "module m;\n/// Does it.\n///   ```agni\n///   @example nope\n///   "
                        "```\n/// @example run\n///   ```agni\n///   fn x() {}\n///   ```\nfn a() {}\n",
                        {}};
    std::vector<Agni::Diagnostic> warnings;
    const auto k_Module = ParseDoc(source, warnings);
    const auto& doc = Named(k_Module.m_Functions, "a").m_Doc;
    auto parsed = Agni::Doc::ParseDocComment(source.m_Text, doc);
    Require(parsed.m_Body.find("@example nope") != std::string::npos, "indented fence keeps @ line");
    Require(parsed.m_Tags.size() == 1 && parsed.m_Tags[0].m_Argument == "run", "one real tag");
    auto examples = Agni::Doc::DocExamples(source.m_Text, doc);
    Require(examples.size() == 1 && examples[0].m_Code == "  fn x() {}\n", "example in indented fence");
}

// Editor Markdown (LSP hover, D310): link text, sections in fixed order, unknown tags dropped.
void EditorMarkdown()
{
    const std::string k_Text = "/// Reads {@link a::b} and `{@link raw}`.\n"
                               "/// @fails missing when\n///   absent\n/// @param n the count\n"
                               "/// @deprecated use {@link c label}\n/// @odd skipped\n"
                               "/// @example run\n/// ```agni\n/// module m;\n/// ```\n";
    const auto k_Comment = Agni::Doc::ParseDocComment(k_Text, {0, k_Text.size()});
    const auto k_Markdown = Agni::Doc::EditorMarkdown(k_Comment);
    Require(k_Markdown == "Reads `a::b` and `{@link raw}`.\n\n**Parameters**\n\n- `n` the count"
                          "\n\n**Fails**\n\n- `missing` when absent\n\n**Deprecated** use label"
                          "\n\n**Example**\n\n```agni\nmodule m;\n```",
            "editor markdown: " + k_Markdown);
}

// Search-index summaries (C bench 4): Markdown marks dropped, text kept.
void PlainText()
{
    auto plain = Agni::Doc::PlainText("Moves *a* **point**; see {@link Point.x} and {@link Side.left the "
                                      "left side}, `a * b`, [the lower one]({@link foo}).");
    Require(plain == "Moves a point; see Point.x and the left side, a * b, the lower one.", "plain text: " + plain);
    plain = Agni::Doc::PlainText("No marks [here] (x) at\nall.");
    Require(plain == "No marks [here] (x) at all.", "plain text verbatim: " + plain);
    // C bench 5: only paired emphasis delimiters go; literal `*` / `_` (math, snake_case) stay.
    plain = Agni::Doc::PlainText("Returns a * b or 2*n for snake_case __bold__ _it_ ***both*** *x.");
    Require(plain == "Returns a * b or 2*n for snake_case bold it both *x.", "plain text literal marks: " + plain);
    // C bench 6 (D340): mixed-length runs pair per CommonMark; only the unpaired mark stays.
    const std::pair<const char*, const char*> k_Mixed[] = {{"***a* b**", "a b"}, {"**c* x", "*c x"},
                                                           {"x *d**", "x d*"},   {"***e***", "e"},
                                                           {"*f**g**h*", "fgh"}, {"a**b*", "a**b*"}};
    for (const auto& [k_Markdown, k_Want] : k_Mixed)
    {
        plain = Agni::Doc::PlainText(k_Markdown);
        Require(plain == k_Want, std::string("plain text mixed runs: ") + k_Markdown + " -> " + plain);
    }
}

// D348 guard: doc_links over every block of a file must scale linearly. The old searches ran to
// the end of the file for each doc line without a `{@link` (quadratic: 4x the blocks -> ~16x
// the time). Ratio of the best of several interleaved runs, 4x blocks: linear ~4, bound 9.
// Shared-host load (tests/host_timing.py): small / large runs alternate so a load burst hits
// both minimums alike, and a failing ratio is re-measured (more attempts when the gate's
// CRUX_TEST_TIMEOUT_SCALE says the host is busy); a quadratic search fails every attempt.
struct LinksCorpus
{
    std::string m_Text;
    std::vector<Agni::Span> m_Docs;
    explicit LinksCorpus(size_t blocks)
    {
        for (size_t i = 0; i < blocks; ++i)
        {
            const size_t k_Start = m_Text.size();
            m_Text += "/// Plain doc line without links.\n/// A second one, see `code`.\n";
            m_Docs.push_back({k_Start, m_Text.size()});
            m_Text += "fn f" + std::to_string(i) + "() {}\n";
        }
    }
    [[nodiscard]]
    auto Seconds() const -> double
    {
        size_t found = 0;
        const auto k_Begin = std::chrono::steady_clock::now();
        for (const auto& doc : m_Docs)
        {
            found += Agni::Doc::DocLinks(m_Text, doc).size();
        }
        const std::chrono::duration<double> k_Took = std::chrono::steady_clock::now() - k_Begin;
        Require(found == 0, "links scaling: no links expected");
        return k_Took.count();
    }
};

// c-debt-batch8 (crux-doc 4 review row): the LSP Docs line scan capped its byte count but
// parse_doc_comment still copied a huge `///` line whole (old: body ~1 MB). Now at most twice
// the editor budget is parsed, cut on a UTF-8 boundary, and the Markdown ends in "...".
void HugeDocLineIsBounded()
{
    const size_t k_Budget = Agni::Lsp::k_MaxCompletionDocBytes;
    for (const std::string& unit : {std::string("x"), std::string("\xc3\xa9")})
    {
        std::string text = "module m;\n/// x";
        for (size_t i = 0; i < 500000; ++i)
        {
            text += unit;
        }
        text += "\nfn f(): i32 { return 0; }\n";
        const auto k_At = text.find("fn f");
        Agni::Lsp::Docs docs;
        const auto& markdown = docs(text, {k_At, k_At + 4});
        Require(markdown.size() <= k_Budget + 3 && markdown.ends_with("..."),
                "huge doc line markdown size " + std::to_string(markdown.size()));
        const auto& body = docs.Comment(text, {k_At, k_At + 4}).m_Body;
        Require(body.size() <= 2 * k_Budget, "huge doc line body size " + std::to_string(body.size()));
        Require(body.starts_with('x') && (body.size() - 1) % unit.size() == 0,
                "huge doc line body cut inside a UTF-8 sequence");
    }
    // Lines below a huge one keep their tags (signature help reads `@param`).
    {
        const std::string k_Tagged =
            "/// " + std::string(500000, 'y') + "\n/// @param x the value\nfn f(x: i32): i32 { return x; }\n";
        const auto k_At = k_Tagged.find("fn f");
        Agni::Lsp::Docs docs;
        const auto& comment = docs.Comment(k_Tagged, {k_At, k_At + 4});
        Require(comment.m_Body.size() <= k_Budget + 1, "huge first line body size");
        Require(comment.m_Tags.size() == 1 && comment.m_Tags[0].m_Name == "param" &&
                    comment.m_Tags[0].m_Argument == "x" && comment.m_Tags[0].m_Text == "the value",
                "huge first line lost its @param tag");
    }
    // A small block is untouched.
    const std::string k_Text = "/// Short.\nfn f(): i32 { return 0; }\n";
    const auto k_At = k_Text.find("fn f");
    Agni::Lsp::Docs docs;
    Require(docs(k_Text, {k_At, k_At + 4}) == "Short.", "small doc block: " + docs(k_Text, {k_At, k_At + 4}));
}

void LinksScaleLinearly()
{
    const LinksCorpus k_SmallCorpus(6000);
    const LinksCorpus k_LargeCorpus(24000);
    double scale = 1;
    if (const auto k_EnvRes = Agni::TryEnvironmentValue("CRUX_TEST_TIMEOUT_SCALE"); k_EnvRes && *k_EnvRes)
    {
        const auto& env = **k_EnvRes;
        char* end = nullptr;
        const double k_Parsed = std::strtod(env.c_str(), &end);
        if (end != env.c_str() && k_Parsed > 1 && k_Parsed < 16)
        {
            scale = k_Parsed;
        }
    }
    const int k_Attempts = 2 + static_cast<int>(scale);
    double ratio = 0;
    for (int attempt = 0; attempt < k_Attempts; ++attempt)
    {
        double small = 1e9;
        double large = 1e9;
        for (int run = 0; run < 5; ++run)
        {
            small = std::min(small, k_SmallCorpus.Seconds());
            large = std::min(large, k_LargeCorpus.Seconds());
        }
        ratio = large / std::max(small, 1e-6);
        std::printf("doc_links scaling: 6k blocks %.4f s, 24k %.4f s, ratio %.1f (bound 9)\n", small, large, ratio);
        if (ratio < 9.0)
        {
            return;
        }
    }
    Require(ratio < 9.0, "doc_links scales superlinearly (D348): ratio " + std::to_string(ratio));
}

} // namespace

// NOLINTNEXTLINE(misc-const-correctness) -- standard main signature
auto main(int argc, char** argv) -> int
{
    Require(argc == 2, "usage: crux-doc-tests <basic.agni>");
    Fixture(argv[1]);
    EdgeCases();
    TrailingAndImport();
    CrlfAndBom();
    IndentedFence();
    EditorMarkdown();
    PlainText();
    LinksScaleLinearly();
    HugeDocLineIsBounded();
    std::puts("Doc comment tests passed.");
    return 0;
}
