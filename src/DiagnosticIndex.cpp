#include "DiagnosticIndex.hpp"

#include "DiagnosticRender.hpp"
#include "support/ToolName.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <iterator>

namespace Agni
{
namespace
{
#include "diagnostic_chapters.inc"
#define DIAGNOSTIC(code, meaning, chapters) {#code, meaning, links_##code},
constexpr DiagnosticCode k_DiagnosticCodes[] = {
#include "diagnostic_index.inc"
};
#undef DIAGNOSTIC
constexpr size_t k_MaxExplainCode = 16;
constexpr std::string_view k_W0925SuppressionHelp =
    "silence with `// allow(W0925)`, `// allow(lossy_cast)`, `// nolint`, `// lint:ignore`, or a comment containing "
    "one of (word-prefix match): intentional, deliberate, by design, on purpose, expected, truncat, wrap, lossy, "
    "narrow, sign, clamp, clamped, bounded, bounds, range, below, above, at most, at least, never negative, "
    "non-negative, nonnegative, positive, maximum, minimum, <=, >=, < , fits, checked, verified, invariant, "
    "guaranteed, exact, known, safe, safety, bit, reinterp, provenance, ffi, abi, c_int, c_size, syscall, win32, "
    "posix";
} // namespace

auto ExplainDiagnostic(std::string_view code) -> std::optional<DiagnosticExplanation>
{
    // Codes are 5 characters (E0202); anything longer is unknown without a copy (R3d phase end
    // security review: the argument is caller input).
    if (code.size() > k_MaxExplainCode)
    {
        return std::nullopt;
    }
    std::string upper(code);
    for (auto& c : upper)
    {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    for (const auto& entry : k_DiagnosticCodes)
    {
        if (upper == entry.m_Code)
        {
            DiagnosticExplanation found{entry.m_Code, entry.m_Meaning, {}};
            for (auto chapter = entry.m_Chapters; chapter->m_File; ++chapter)
            {
                found.m_Chapters.push_back(*chapter);
            }
            return found;
        }
    }
    return std::nullopt;
}
namespace
{
// "06-borrowing.md" -> "6".
auto ChapterNumber(const char* file) -> std::string
{
    std::string number;
    for (const char* c = file; *c >= '0' && *c <= '9'; ++c)
    {
        number += *c;
    }
    const auto k_First = number.find_first_not_of('0');
    return k_First == std::string::npos ? number : number.substr(k_First);
}
auto ChapterLabel(const DiagnosticChapter& chapter) -> std::string
{
    std::string label = "chapter " + ChapterNumber(chapter.m_File) + ", " + chapter.m_Title;
    if (*chapter.m_Section)
    {
        label += ", section \"" + std::string(chapter.m_Section) + '"';
    }
    return label;
}
} // namespace
auto ManualLink(const DiagnosticExplanation& explanation) -> std::string
{
    if (explanation.m_Chapters.empty())
    {
        return "13-diagnostics.md#code-index";
    }
    const auto& chapter = explanation.m_Chapters[0];
    std::string link = chapter.m_File;
    if (*chapter.m_Anchor)
    {
        link += std::string("#") + chapter.m_Anchor;
    }
    else if (link == "13-diagnostics.md")
    {
        link += "#code-index";
    }
    return link;
}
auto ExplainText(const DiagnosticExplanation& explanation) -> std::string
{
    std::string out;
    out += explanation.m_Code;
    out += ": ";
    out += explanation.m_Meaning;
    out += '\n';
    if (explanation.m_Code == "W0925")
    {
        out += "  suppress: ";
        out += k_W0925SuppressionHelp;
        out += '\n';
    }
    for (const auto& chapter : explanation.m_Chapters)
    {
        out += "  manual: " + ChapterLabel(chapter) + " (docs/manual/" + chapter.m_File;
        if (*chapter.m_Anchor)
        {
            out += std::string("#") + chapter.m_Anchor;
        }
        out += ")\n";
    }
    if (explanation.m_Chapters.empty())
    {
        out += "  manual: chapter 13, Reading diagnostics "
               "(docs/manual/13-diagnostics.md#code-index)\n";
    }
    return out;
}
auto ExplainMarkdown(const DiagnosticExplanation& explanation, std::string_view manualUri) -> std::string
{
    std::string out = "**";
    out += explanation.m_Code;
    out += "**: ";
    out += explanation.m_Meaning;
    if (explanation.m_Code == "W0925")
    {
        out += "\n\nSuppress: ";
        out += k_W0925SuppressionHelp;
    }
    for (const auto& chapter : explanation.m_Chapters)
    {
        out += "\n\nManual: ";
        const auto k_Label = ChapterLabel(chapter);
        if (manualUri.empty())
        {
            out += k_Label;
        }
        else
        {
            out += '[' + k_Label + "](" + std::string(manualUri) + chapter.m_File;
            if (*chapter.m_Anchor)
            {
                out += std::string("#") + chapter.m_Anchor;
            }
            out += ')';
        }
    }
    return out;
}
auto ExplainTextFormatted(const DiagnosticExplanation& explanation, bool color) -> std::string
{
    if (!color)
    {
        return ExplainText(explanation);
    }
    const auto k_P = MakeAnsiPalette(true);
    const char k_First = explanation.m_Code.empty() ? '\0' : explanation.m_Code[0];
    const auto k_CodeColor = (k_First == 'E' || k_First == 'P' || k_First == 'F') ? k_P.m_RedBold
                             : k_First == 'W'                                     ? k_P.m_YellowBold
                                                                                  : k_P.m_CyanBold;
    std::string out;
    out += k_CodeColor;
    out += explanation.m_Code;
    out += k_P.m_Reset;
    out += ": ";
    out += k_P.m_Bold;
    out += explanation.m_Meaning;
    out += k_P.m_Reset;
    out += '\n';
    if (explanation.m_Code == "W0925")
    {
        out += "  ";
        out += k_P.m_CyanBold;
        out += "suppress:";
        out += k_P.m_Reset;
        out += ' ';
        out += k_W0925SuppressionHelp;
        out += '\n';
    }
    for (const auto& chapter : explanation.m_Chapters)
    {
        out += "  ";
        out += k_P.m_CyanBold;
        out += "manual:";
        out += k_P.m_Reset;
        out += ' ';
        out += ChapterLabel(chapter);
        out += " (docs/manual/";
        out += chapter.m_File;
        if (*chapter.m_Anchor)
        {
            out += std::string("#") + chapter.m_Anchor;
        }
        out += ")\n";
    }
    if (explanation.m_Chapters.empty())
    {
        out += "  ";
        out += k_P.m_CyanBold;
        out += "manual:";
        out += k_P.m_Reset;
        out += " chapter 13, Reading diagnostics (docs/manual/13-diagnostics.md#code-index)\n";
    }
    return out;
}

auto RunExplain(int argc, const char* const* argv) -> int
{
    // argv[0] = "explain"
    const auto k_Cli = k_ToolName;
    const auto k_Usage = [k_Cli]()
    {
        std::cerr << "usage: " << k_Cli << " explain CODE [--color=auto|always|never]   (for example " << k_Cli
                  << " explain E0202)\n";
        return 2;
    };
    std::string colorFlag;
    std::string codeArg;
    for (int i = 1; i < argc; ++i)
    {
        const std::string_view k_Arg(argv[i]);
        if (k_Arg.starts_with("--color="))
        {
            colorFlag = std::string(k_Arg.substr(8));
            if (!ValidColorValue(colorFlag))
            {
                std::cerr << k_Cli << " explain: --color takes auto, always or never\n";
                return 2;
            }
        }
        else if (k_Arg == "--color" && i + 1 < argc)
        {
            colorFlag = argv[++i];
            if (!ValidColorValue(colorFlag))
            {
                std::cerr << k_Cli << " explain: --color takes auto, always or never\n";
                return 2;
            }
        }
        else if (k_Arg.starts_with('-') || !codeArg.empty())
        {
            return k_Usage();
        }
        else
        {
            codeArg = std::string(k_Arg);
        }
    }
    if (codeArg.empty())
    {
        return k_Usage();
    }
    const auto k_Found = ExplainDiagnostic(codeArg);
    if (!k_Found)
    {
        // Echo at most max_explain_code characters of the argument.
        std::fprintf(stderr,
                     "%.*s explain: unknown code '%.*s%s' (codes look like E0202, W0700, P0001, F0001; "
                     "the index is manual chapter 13)\n",
                     static_cast<int>(k_Cli.size()), k_Cli.data(),
                     static_cast<int>(std::min(codeArg.size(), k_MaxExplainCode)), codeArg.c_str(),
                     codeArg.size() > k_MaxExplainCode ? "..." : "");
        return 1;
    }
    const bool k_UseColor = ResolveColor(colorFlag, false, true);
    const auto k_Text = ExplainTextFormatted(*k_Found, k_UseColor);
    std::cout.write(k_Text.data(), static_cast<std::streamsize>(k_Text.size()));
    return 0;
}
} // namespace Agni
