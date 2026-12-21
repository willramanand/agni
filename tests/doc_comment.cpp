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
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

void require(bool value, const std::string& message) {
    if (!value) {
        throw std::runtime_error(message);
    }
}

template <class T> const T& named(const std::vector<T>& items, const std::string& name) {
    for (const auto& item : items) {
        if (item.m_Name == name) {
            return item;
        }
    }
    throw std::runtime_error("no item " + name);
}

std::string slice(const Agni::Source& source, Agni::Span span) {
    return source.m_Text.substr(span.m_Start, span.m_End - span.m_Start);
}

void fixture(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    require(bool(in), "cannot open " + path);
    std::stringstream text;
    text << in.rdbuf();
    Agni::Source source{path, text.str(), {}};
    std::vector<Agni::Trivia> trivia;
    auto tokens = Agni::Lex(source, &trivia);
    auto module = Agni::Parse(source, tokens);
    require(source.m_Diagnostics.empty(), "fixture parses");
    auto warnings = Agni::Doc::AttachDocComments(source, tokens, trivia, module);

    // Module doc: block above `module geo;`.
    auto module_doc = Agni::Doc::ParseDocComment(source.m_Text, module.m_Doc);
    require(module_doc.m_Body == "Geometry helpers. Second sentence.\n\nMore detail.", "module body");
    require(module_doc.m_Summary == "Geometry helpers.", "module summary");

    // Struct + field (with and without `pub`), enum + variant.
    const auto& point = named(module.m_Structures, "Point");
    require(slice(source, point.m_Doc) == "/// A point on the grid.", "struct doc");
    require(Agni::Doc::ParseDocComment(source.m_Text, named(point.m_Fields, "x").m_Doc).m_Body ==
                "Horizontal position.",
            "pub field doc");
    require(named(point.m_Fields, "y").m_Doc.m_End == 0, "undocumented field has no doc");
    const auto& error = named(module.m_Enumerations, "LoadError");
    require(Agni::Doc::ParseDocComment(source.m_Text, error.m_Doc).m_Summary ==
                "Why a point fails to load.",
            "enum doc");
    require(Agni::Doc::ParseDocComment(source.m_Text, named(error.m_Variants, "missing").m_Doc).m_Body ==
                "The file is missing.",
            "variant doc");
    require(named(error.m_Variants, "invalid").m_Doc.m_End == 0, "undocumented variant");

    // fn with params / returns / fails / example; a fenced `@` line stays body.
    auto scale = Agni::Doc::ParseDocComment(source.m_Text, named(module.m_Functions, "scale").m_Doc);
    require(scale.m_Summary == "Scales a value.", "fn summary");
    require(scale.m_Body.find("@not_a_tag inside a fence") != std::string::npos, "fenced @ is body");
    require(scale.m_Tags.size() == 5, "five tags");
    require(scale.m_Tags[0].m_Name == "param" && scale.m_Tags[0].m_Argument == "value" &&
                scale.m_Tags[0].m_Text == "the input,\n  wrapped onto a second line",
            "param continues on the next line");
    require(scale.m_Tags[1].m_Argument == "factor" && scale.m_Tags[1].m_Text == "how much", "param 2");
    require(scale.m_Tags[2].m_Name == "returns" && scale.m_Tags[2].m_Argument.empty() &&
                scale.m_Tags[2].m_Text == "the scaled value",
            "returns");
    require(scale.m_Tags[3].m_Name == "fails" && scale.m_Tags[3].m_Argument == "missing" &&
                scale.m_Tags[3].m_Text == "when absent",
            "fails variant");
    require(scale.m_Tags[4].m_Name == "example" && scale.m_Tags[4].m_Argument == "run expect-exit=0" &&
                scale.m_Tags[4].m_Text == "```agni\nmodule m;\n```",
            "example attrs + fence");
    require(slice(source, scale.m_Tags[2].m_Span) == "@returns the scaled value", "tag span");
    require(named(module.m_Functions, "tail").m_Doc.m_End == 0, "blank line breaks attachment");

    // W0701: inside a body, and above a blank line.
    require(warnings.size() == 2, "two orphan blocks, got " + std::to_string(warnings.size()));
    for (const auto& warning : warnings) {
        require(warning.m_Code == "W0701", "orphan code");
    }
    require(slice(source, warnings[0].m_Span) == "/// orphan inside a body", "orphan 1");
    require(slice(source, warnings[1].m_Span) == "/// orphan above a blank line", "orphan 2");
}

void edge_cases() {
    // `////` is a plain comment; a plain comment between block and item breaks attachment; a block
    // at end of file is an orphan; an `@target` line belongs to the item below the block.
    Agni::Source source{"edge.agni",
                        "module m;\n//// not doc\nfn a() {}\n/// broken\n// plain\nfn b() {}\n"
                        "/// targeted\n@target::os(\"linux\")\nfn c() {}\n/// end",
                        {}};
    std::vector<Agni::Trivia> trivia;
    auto tokens = Agni::Lex(source, &trivia);
    auto module = Agni::Parse(source, tokens);
    require(source.m_Diagnostics.empty(), "edge parses");
    auto warnings = Agni::Doc::AttachDocComments(source, tokens, trivia, module);
    require(named(module.m_Functions, "a").m_Doc.m_End == 0, "//// is not doc");
    require(named(module.m_Functions, "b").m_Doc.m_End == 0, "plain comment breaks attachment");
    require(slice(source, named(module.m_Functions, "c").m_Doc) == "/// targeted", "@target item doc");
    require(warnings.size() == 2, "broken + end orphans");
}

void trailing_and_import() {
    // A `///` after code on its line documents nothing (W0701), never the next item; a block above
    // `import` is an orphan too (imports are not documented items).
    Agni::Source source{
        "trail.agni",
        "module m;\n/// on import\nimport std::io;\nconst A: i32 = 1; /// the answer\n"
        "const B: i32 = 2;\n",
        {}};
    std::vector<Agni::Trivia> trivia;
    auto tokens = Agni::Lex(source, &trivia);
    auto module = Agni::Parse(source, tokens);
    require(source.m_Diagnostics.empty(), "trail parses");
    auto warnings = Agni::Doc::AttachDocComments(source, tokens, trivia, module);
    require(named(module.m_Constants, "B").m_Doc.m_End == 0, "trailing /// does not document B");
    require(warnings.size() == 2,
            "import + trailing orphans, got " + std::to_string(warnings.size()));
    require(slice(source, warnings[0].m_Span) == "/// on import", "import orphan");
    require(slice(source, warnings[1].m_Span) == "/// the answer", "trailing orphan");
}

Agni::Module parse_doc(Agni::Source& source, std::vector<Agni::Diagnostic>& warnings) {
    std::vector<Agni::Trivia> trivia;
    auto tokens = Agni::Lex(source, &trivia);
    auto module = Agni::Parse(source, tokens);
    require(source.m_Diagnostics.empty(), source.m_Path + " parses");
    warnings = Agni::Doc::AttachDocComments(source, tokens, trivia, module);
    return module;
}

void crlf_and_bom() {
    // CRLF lines: the `\r` never lands in body / tag text; blocks still attach.
    Agni::Source crlf{
        "crlf.agni",
        "/// Mod doc.\r\nmodule m;\r\n/// Adds.\r\n/// More.\r\n/// @returns the sum\r\n"
        "///   on two lines\r\nfn a() {}\r\n",
        {}};
    std::vector<Agni::Diagnostic> warnings;
    auto module = parse_doc(crlf, warnings);
    require(warnings.empty(), "crlf: no orphan");
    auto fn = Agni::Doc::ParseDocComment(crlf.m_Text, named(module.m_Functions, "a").m_Doc);
    require(fn.m_Body == "Adds.\nMore." && fn.m_Summary == "Adds.", "crlf body: " + fn.m_Body);
    require(fn.m_Tags.size() == 1 && fn.m_Tags[0].m_Text == "the sum\n  on two lines", "crlf tag text");
    require(Agni::Doc::ParseDocComment(crlf.m_Text, module.m_Doc).m_Body == "Mod doc.", "crlf module");

    // A UTF-8 BOM before a `///` on the first line: the line still starts the block, so the
    // module doc attaches (it used to be an orphan: the BOM bytes counted as code before it).
    Agni::Source bom{"bom.agni", "\xEF\xBB\xBF/// Mod doc.\nmodule m;\n", {}};
    auto bom_module = parse_doc(bom, warnings);
    require(warnings.empty(), "bom: module doc is no orphan");
    require(Agni::Doc::ParseDocComment(bom.m_Text, bom_module.m_Doc).m_Body == "Mod doc.", "bom doc");
}

void indented_fence() {
    // An `@` line inside an indented fence (`///   ```agni`) is body, not a tag; the example
    // fence is found through the indent too.
    Agni::Source source{
        "fence.agni",
        "module m;\n/// Does it.\n///   ```agni\n///   @example nope\n///   "
        "```\n/// @example run\n///   ```agni\n///   fn x() {}\n///   ```\nfn a() {}\n",
        {}};
    std::vector<Agni::Diagnostic> warnings;
    auto module = parse_doc(source, warnings);
    const auto& doc = named(module.m_Functions, "a").m_Doc;
    auto parsed = Agni::Doc::ParseDocComment(source.m_Text, doc);
    require(parsed.m_Body.find("@example nope") != std::string::npos, "indented fence keeps @ line");
    require(parsed.m_Tags.size() == 1 && parsed.m_Tags[0].m_Argument == "run", "one real tag");
    auto examples = Agni::Doc::DocExamples(source.m_Text, doc);
    require(examples.size() == 1 && examples[0].m_Code == "  fn x() {}\n",
            "example in indented fence");
}

// Editor Markdown (LSP hover, D310): link text, sections in fixed order, unknown tags dropped.
void editor_markdown() {
    const std::string text = "/// Reads {@link a::b} and `{@link raw}`.\n"
                             "/// @fails missing when\n///   absent\n/// @param n the count\n"
                             "/// @deprecated use {@link c label}\n/// @odd skipped\n"
                             "/// @example run\n/// ```agni\n/// module m;\n/// ```\n";
    auto comment = Agni::Doc::ParseDocComment(text, {0, text.size()});
    auto markdown = Agni::Doc::EditorMarkdown(comment);
    require(markdown == "Reads `a::b` and `{@link raw}`.\n\n**Parameters**\n\n- `n` the count"
                        "\n\n**Fails**\n\n- `missing` when absent\n\n**Deprecated** use label"
                        "\n\n**Example**\n\n```agni\nmodule m;\n```",
            "editor markdown: " + markdown);
}

// Search-index summaries (C bench 4): Markdown marks dropped, text kept.
void plain_text() {
    auto plain =
        Agni::Doc::PlainText("Moves *a* **point**; see {@link Point.x} and {@link Side.left the "
                              "left side}, `a * b`, [the lower one]({@link foo}).");
    require(plain == "Moves a point; see Point.x and the left side, a * b, the lower one.",
            "plain text: " + plain);
    plain = Agni::Doc::PlainText("No marks [here] (x) at\nall.");
    require(plain == "No marks [here] (x) at all.", "plain text verbatim: " + plain);
    // C bench 5: only paired emphasis delimiters go; literal `*` / `_` (math, snake_case) stay.
    plain =
        Agni::Doc::PlainText("Returns a * b or 2*n for snake_case __bold__ _it_ ***both*** *x.");
    require(plain == "Returns a * b or 2*n for snake_case bold it both *x.",
            "plain text literal marks: " + plain);
    // C bench 6 (D340): mixed-length runs pair per CommonMark; only the unpaired mark stays.
    const std::pair<const char*, const char*> mixed[] = {{"***a* b**", "a b"}, {"**c* x", "*c x"},
                                                         {"x *d**", "x d*"},   {"***e***", "e"},
                                                         {"*f**g**h*", "fgh"}, {"a**b*", "a**b*"}};
    for (const auto& [markdown, want] : mixed) {
        plain = Agni::Doc::PlainText(markdown);
        require(plain == want, std::string("plain text mixed runs: ") + markdown + " -> " + plain);
    }
}

// D348 guard: doc_links over every block of a file must scale linearly. The old searches ran to
// the end of the file for each doc line without a `{@link` (quadratic: 4x the blocks -> ~16x
// the time). Ratio of the best of several interleaved runs, 4x blocks: linear ~4, bound 9.
// Shared-host load (tests/host_timing.py): small / large runs alternate so a load burst hits
// both minimums alike, and a failing ratio is re-measured (more attempts when the gate's
// CRUX_TEST_TIMEOUT_SCALE says the host is busy); a quadratic search fails every attempt.
struct LinksCorpus {
    std::string text;
    std::vector<Agni::Span> docs;
    explicit LinksCorpus(size_t blocks) {
        for (size_t i = 0; i < blocks; ++i) {
            const size_t start = text.size();
            text += "/// Plain doc line without links.\n/// A second one, see `code`.\n";
            docs.push_back({start, text.size()});
            text += "fn f" + std::to_string(i) + "() {}\n";
        }
    }
    double seconds() const {
        size_t found = 0;
        const auto begin = std::chrono::steady_clock::now();
        for (const auto& doc : docs) {
            found += Agni::Doc::DocLinks(text, doc).size();
        }
        const std::chrono::duration<double> took = std::chrono::steady_clock::now() - begin;
        require(found == 0, "links scaling: no links expected");
        return took.count();
    }
};

// c-debt-batch8 (crux-doc 4 review row): the LSP Docs line scan capped its byte count but
// parse_doc_comment still copied a huge `///` line whole (old: body ~1 MB). Now at most twice
// the editor budget is parsed, cut on a UTF-8 boundary, and the Markdown ends in "...".
void huge_doc_line_is_bounded() {
    const size_t budget = Agni::Lsp::k_MaxCompletionDocBytes;
    for (const std::string& unit : {std::string("x"), std::string("\xc3\xa9")}) {
        std::string text = "module m;\n/// x";
        for (size_t i = 0; i < 500000; ++i) {
            text += unit;
        }
        text += "\nfn f(): i32 { return 0; }\n";
        const auto at = text.find("fn f");
        Agni::Lsp::Docs docs;
        const auto& markdown = docs(text, {at, at + 4});
        require(markdown.size() <= budget + 3 && markdown.ends_with("..."),
                "huge doc line markdown size " + std::to_string(markdown.size()));
        const auto& body = docs.Comment(text, {at, at + 4}).m_Body;
        require(body.size() <= 2 * budget,
                "huge doc line body size " + std::to_string(body.size()));
        require(body.starts_with('x') && (body.size() - 1) % unit.size() == 0,
                "huge doc line body cut inside a UTF-8 sequence");
    }
    // Lines below a huge one keep their tags (signature help reads `@param`).
    {
        std::string tagged = "/// " + std::string(500000, 'y') +
                             "\n/// @param x the value\nfn f(x: i32): i32 { return x; }\n";
        const auto at = tagged.find("fn f");
        Agni::Lsp::Docs docs;
        const auto& comment = docs.Comment(tagged, {at, at + 4});
        require(comment.m_Body.size() <= budget + 1, "huge first line body size");
        require(comment.m_Tags.size() == 1 && comment.m_Tags[0].m_Name == "param" &&
                    comment.m_Tags[0].m_Argument == "x" && comment.m_Tags[0].m_Text == "the value",
                "huge first line lost its @param tag");
    }
    // A small block is untouched.
    const std::string text = "/// Short.\nfn f(): i32 { return 0; }\n";
    const auto at = text.find("fn f");
    Agni::Lsp::Docs docs;
    require(docs(text, {at, at + 4}) == "Short.", "small doc block: " + docs(text, {at, at + 4}));
}

void links_scale_linearly() {
    const LinksCorpus small_corpus(6000), large_corpus(24000);
    double scale = 1;
    if (const auto env_res = Agni::TryEnvironmentValue("CRUX_TEST_TIMEOUT_SCALE");
        env_res && *env_res) {
        const auto& env = **env_res;
        char* end = nullptr;
        const double parsed = std::strtod(env.c_str(), &end);
        if (end != env.c_str() && parsed > 1 && parsed < 16) {
            scale = parsed;
        }
    }
    const int attempts = 2 + static_cast<int>(scale);
    double ratio = 0;
    for (int attempt = 0; attempt < attempts; ++attempt) {
        double small = 1e9, large = 1e9;
        for (int run = 0; run < 5; ++run) {
            small = std::min(small, small_corpus.seconds());
            large = std::min(large, large_corpus.seconds());
        }
        ratio = large / std::max(small, 1e-6);
        std::printf("doc_links scaling: 6k blocks %.4f s, 24k %.4f s, ratio %.1f (bound 9)\n",
                    small, large, ratio);
        if (ratio < 9.0) {
            return;
        }
    }
    require(ratio < 9.0, "doc_links scales superlinearly (D348): ratio " + std::to_string(ratio));
}

} // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2, "usage: crux-doc-tests <basic.agni>");
        fixture(argv[1]);
        edge_cases();
        trailing_and_import();
        crlf_and_bom();
        indented_fence();
        editor_markdown();
        plain_text();
        links_scale_linearly();
        huge_doc_line_is_bounded();
        std::puts("Doc comment tests passed.");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Doc comment test failed: %s\n", error.what());
        return 1;
    }
}
