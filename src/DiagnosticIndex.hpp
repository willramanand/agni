#pragma once
// The diagnostic registry lives in diagnostic_index.inc. The generator resolves chapter links.
// `agni explain` and the language server (diagnostic link, hover) read it.
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Agni
{
struct DiagnosticChapter
{
    const char* m_File;    // "06-borrowing.md"
    const char* m_Title;   // the chapter's `#` heading
    const char* m_Section; // `##` heading where the code is shown, "" when none
    const char* m_Anchor;  // GitHub-style anchor of the section, "" when none
};
struct DiagnosticCode
{
    const char* m_Code;
    const char* m_Meaning;
    const DiagnosticChapter* m_Chapters; // terminated by a null file
};
struct DiagnosticExplanation
{
    std::string_view m_Code, m_Meaning;
    std::vector<DiagnosticChapter> m_Chapters;
};
// The index row for `code` (`E0202`, case-insensitive); nullopt for an unknown code.
auto ExplainDiagnostic(std::string_view code) -> std::optional<DiagnosticExplanation>;
// Plain text for `agni explain`: the row + where the manual shows the code.
auto ExplainText(const DiagnosticExplanation& explanation) -> std::string;
// Markdown for editors: bold code, meaning, chapters (linked to `manual_uri` + file when it is
// non-empty, a directory URI ending in '/').
auto ExplainMarkdown(const DiagnosticExplanation& explanation, std::string_view manualUri) -> std::string;
// The manual link of the code, relative to docs/manual/: the first chapter's section
// (`06-borrowing.md#anchor`), its file when the chapter does not show the code under a section,
// else the index row (`13-diagnostics.md#code-index`).
auto ManualLink(const DiagnosticExplanation& explanation) -> std::string;
// `agni explain CODE`: prints to stdout; 0 on success, 1 for an unknown code, 2 for bad usage.
auto RunExplain(int argc, const char* const* argv) -> int;
} // namespace Agni
