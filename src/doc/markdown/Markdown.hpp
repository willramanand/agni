#pragma once

// Markdown subset -> HTML (docs/history.md#crux-doc "HTML site", D307): the
// same subset and output as scripts/build_manual.py's Converter, so the manual
// and API docs render alike. ATX headings (`#`..`###`), paragraphs, `-` / `*` /
// `1.` lists nested by indent, fenced code (manual fence badges), inline code,
// `*em*` / `**strong**`, `[label](target)`, pipe tables, `>` notes. Anything
// else (raw HTML, images, an unbalanced backtick, ...) is an error, not a
// silent loss. Shared vectors: tests/doc/markdown_cases.json (C++ test +
// tests/test_manual_site.py).
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>

namespace Agni::Doc
{

struct MarkdownOptions
{
    // Local pages such as `[label](01-tour.md#anchor)` become HTML links. Other
    // targets must be `http(s)://` or `#anchor`.
    std::set<std::string, std::less<>> m_Known;
    // The manual needs exactly one `#` title per page; doc comments have none.
    bool m_RequireTitle = false;
};

struct Markdown
{
    std::string m_Html;
    std::string m_Title; // the `#` heading text without `*` / backticks
    // First error as `<line>: <message>` (1-based line); `m_Html` is then empty.
    std::optional<std::string> m_Error;
};

[[nodiscard]]
auto RenderMarkdown(std::string_view text, const MarkdownOptions& options = {}) noexcept -> Markdown;

} // namespace Agni::Doc
