// textDocument/foldingRange and textDocument/selectionRange
// (history.md#editor-tooling-r3 R3b.7, D236): syntax only, from the tolerant
// text scan, so they answer on text that does not parse and never wait for an
// analysis.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

#include "lsp/Bounds.hpp"
#include "lsp/Documents.hpp"
#include "lsp/Positions.hpp"
#include "lsp/Protocol.hpp"
#include "lsp/Server.hpp"
#include "lsp/TextScan.hpp"
#include "protocol/Json.hpp"
#include "source/Span.hpp"

namespace Agni::Lsp
{
using Agni::Protocol::Json;
namespace
{
auto Blank(char c) -> bool
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}
auto IdentifierChar(char c) -> bool
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}
// The part of [start, end) without leading / trailing whitespace.
auto Trimmed(const std::string& text, size_t start, size_t end) -> Span
{
    end = std::min(end, text.size());
    start = std::min(start, end);
    while (start < end && Blank(text[start]))
    {
        ++start;
    }
    while (end > start && Blank(text[end - 1]))
    {
        --end;
    }
    return {start, end};
}
// The maximal whitespace runs of a text, so trimming a span is two binary
// searches however long the whitespace is (a client can send a document that is
// one huge blank frame).
class BlankRuns
{
public:
    explicit BlankRuns(const std::string& text) : m_Size(text.size())
    {
        for (size_t i = 0; i < text.size();)
        {
            if (!Blank(text[i]))
            {
                ++i;
                continue;
            }
            const auto k_Start = i;
            while (i < text.size() && Blank(text[i]))
            {
                ++i;
            }
            m_Runs.push_back({k_Start, i});
        }
    }
    // The part of [start, end) without leading / trailing whitespace; same result
    // as trimmed().
    [[nodiscard]]
    auto Trimmed(size_t start, size_t end) const -> Span
    {
        end = std::min(end, m_Size);
        start = std::min(start, end);
        if (const auto* run = Covering(start); run != nullptr && start < end)
        {
            start = std::min(run->m_End, end);
        }
        if (end > start)
        {
            if (const auto* run = Covering(end - 1); run != nullptr)
            {
                end = std::max(run->m_Start, start);
            }
        }
        return {start, end};
    }

private:
    // The run holding byte `at`, or null.
    [[nodiscard]]
    auto Covering(size_t at) const -> const Span*
    {
        const auto k_It = std::upper_bound(m_Runs.begin(), m_Runs.end(), at,
                                           [](size_t value, const Span& run)
                                           {
                                               return value < run.m_Start;
                                           });
        if (k_It == m_Runs.begin() || (k_It - 1)->m_End <= at)
        {
            return nullptr;
        }
        return &*(k_It - 1);
    }
    size_t m_Size;
    std::vector<Span> m_Runs;
};
struct Fold
{
    size_t m_Start, m_End;
    const char* m_Kind; // null: a region
};
} // namespace

auto Server::FoldingRanges(Document& document) -> Json
{
    const auto& text = document.m_Text;
    const LineIndex k_Lines(text);
    const auto k_Scan = ScanText(text);
    std::vector<Fold> folds;
    // Brackets that span lines. A closer that opens its own line stays visible.
    for (const auto& frame : k_Scan.m_Frames)
    {
        if (frame.m_End == TextScan::k_Unclosed)
        {
            continue;
        }
        const auto k_First = k_Lines.LineOf(frame.m_Start);
        auto last = k_Lines.LineOf(frame.m_End);
        if (last > k_First)
        {
            const auto k_Begin = k_Lines.LineStart(last);
            const auto k_Content = text.find_first_not_of(" \t", k_Begin);
            if (k_Content == frame.m_End)
            {
                --last;
            }
            if (last > k_First)
            {
                folds.push_back({k_First, last, nullptr});
            }
        }
    }
    // Block comments, and runs of whole-line `//` comments (`///` docs included).
    std::optional<std::pair<size_t, size_t>> run; // first / last line of the open run
    const auto k_Flush = [&]
    {
        if (run && run->second > run->first)
        {
            folds.push_back({run->first, run->second, "comment"});
        }
        run.reset();
    };
    for (const auto& token : k_Scan.m_Tokens)
    {
        if (token.m_Kind == ScanToken::Kind::String)
        {
            continue;
        }
        const auto k_First = k_Lines.LineOf(token.m_Span.m_Start);
        if (token.m_Kind == ScanToken::Kind::BlockComment)
        {
            k_Flush();
            const auto k_Last = k_Lines.LineOf(token.m_Span.m_End > 0 ? token.m_Span.m_End - 1 : 0);
            if (token.m_Closed && k_Last > k_First)
            {
                folds.push_back({k_First, k_Last, "comment"});
            }
            continue;
        }
        const bool k_WholeLine = text.find_first_not_of(" \t", k_Lines.LineStart(k_First)) == token.m_Span.m_Start;
        if (!k_WholeLine)
        {
            k_Flush();
        }
        else if (run && k_First == run->second + 1)
        {
            run->second = k_First;
        }
        else
        {
            k_Flush();
            run = {k_First, k_First};
        }
    }
    k_Flush();
    // Consecutive `import` statements (only whitespace between them).
    for (size_t i = 0; i < k_Scan.m_Imports.size();)
    {
        size_t j = i;
        while (j + 1 < k_Scan.m_Imports.size() &&
               Trimmed(text, k_Scan.m_Imports[j].m_End, k_Scan.m_Imports[j + 1].m_Start).m_Start ==
                   k_Scan.m_Imports[j + 1].m_Start)
        {
            ++j;
        }
        const auto k_First = k_Lines.LineOf(k_Scan.m_Imports[i].m_Start);
        const auto k_Last = k_Lines.LineOf(std::max(k_Scan.m_Imports[j].m_Start, k_Scan.m_Imports[j].m_End - 1));
        if (k_Last > k_First)
        {
            folds.push_back({k_First, k_Last, "imports"});
        }
        i = j + 1;
    }
    // One fold per start line (the longest), in line order.
    std::sort(folds.begin(), folds.end(),
              [](const Fold& a, const Fold& b)
              {
                  return a.m_Start != b.m_Start ? a.m_Start < b.m_Start : a.m_End > b.m_End;
              });
    // Json only for the first max_folding_ranges folds: the cap bounds the work
    // and memory, not just the response, so a million one-line folds never build
    // a million objects.
    auto result = Json::Array();
    size_t previous = SIZE_MAX;
    size_t total = 0;
    for (const auto& fold : folds)
    {
        if (fold.m_Start == previous)
        {
            continue;
        }
        previous = fold.m_Start;
        if (++total > k_MaxFoldingRanges)
        {
            continue;
        }
        auto item = Json::Object()
                        .Set("startLine", Json::Number(static_cast<int64_t>(fold.m_Start)))
                        .Set("endLine", Json::Number(static_cast<int64_t>(fold.m_End)));
        if (fold.m_Kind)
        {
            item.Set("kind", Json::String(fold.m_Kind));
        }
        result.Push(std::move(item));
    }
    if (total > k_MaxFoldingRanges)
    {
        ++m_Stats.m_TruncatedResponses;
        ShowMessage(2, "textDocument/foldingRange: " + std::to_string(total) + " results, showing the first " +
                           std::to_string(k_MaxFoldingRanges));
    }
    return result;
}

auto Server::SelectionRanges(Document& document, const Json& params) const -> Json
{
    const auto& text = document.m_Text;
    const LineIndex k_Lines(text);
    std::vector<size_t> offsets;
    for (const auto& position : params.Get("positions")->Items())
    {
        // Positions were validated; a past-the-end one clamps to the text end,
        // never to 0.
        offsets.push_back(std::min(k_Lines.Offset(&position, m_Utf8).value_or(text.size()), text.size()));
    }
    auto sorted = offsets;
    std::sort(sorted.begin(), sorted.end());
    const auto k_Scan = ScanText(text, sorted);
    const BlankRuns k_Blanks(text);
    auto result = Json::Array();
    for (const auto k_Offset : offsets)
    {
        const auto k_Rank =
            static_cast<size_t>(std::lower_bound(sorted.begin(), sorted.end(), k_Offset) - sorted.begin());
        std::vector<Span> chain;
        // Each level must hold the one before it, and a level may not repeat.
        const auto k_Push = [&](size_t start, size_t end, bool lastLevel = false)
        {
            if (start > end || chain.size() + (lastLevel ? 0 : 1) >= k_MaxSelectionLevels)
            {
                return;
            }
            if (!chain.empty())
            {
                const auto& inner = chain.back();
                if (start > inner.m_Start || end < inner.m_End || (start == inner.m_Start && end == inner.m_End))
                {
                    return;
                }
            }
            chain.push_back({start, end});
        };
        // The text literal / comment under the cursor, else the word (empty: the
        // cursor itself).
        if (const auto* token = k_Scan.TokenAt(k_Offset))
        {
            size_t from = k_Offset;
            size_t to = k_Offset;
            while (from > 0 && IdentifierChar(text[from - 1]))
            {
                --from;
            }
            while (to < token->m_Span.m_End && IdentifierChar(text[to]))
            {
                ++to;
            }
            k_Push(from, to);
            if (token->m_Kind == ScanToken::Kind::String && token->m_Closed)
            {
                k_Push(token->m_Span.m_Start + 1, token->m_Span.m_End - 1);
            }
            k_Push(token->m_Span.m_Start, token->m_Span.m_End);
        }
        else
        {
            size_t from = k_Offset;
            size_t to = k_Offset;
            while (from > 0 && IdentifierChar(text[from - 1]))
            {
                --from;
            }
            while (to < text.size() && IdentifierChar(text[to]))
            {
                ++to;
            }
            k_Push(from, to);
        }
        // Frames, innermost out: the segment (statement / argument / field) holding
        // the cursor, the text between the brackets, then the brackets themselves.
        const auto k_Climb = [&](int32_t frameId)
        {
            const bool k_DocumentLevel = frameId < 0;
            const auto k_Cuts = k_Scan.Cuts(frameId);
            const auto k_Here = std::lower_bound(k_Cuts.begin(), k_Cuts.end(), k_Offset,
                                                 [](const ScanCut& cut, size_t at)
                                                 {
                                                     return cut.m_End < at;
                                                 });
            const auto k_Index = static_cast<size_t>(k_Here - k_Cuts.begin());
            size_t open = 0;
            size_t close = text.size();
            if (!k_DocumentLevel)
            {
                const auto& frame = k_Scan.m_Frames[static_cast<size_t>(frameId)];
                open = frame.m_Start + 1;
                close = frame.m_End == TextScan::k_Unclosed ? text.size() : frame.m_End;
            }
            const auto k_Begin = k_Index > 0 ? std::max<size_t>(k_Cuts[k_Index - 1].m_Next, open) : open;
            const auto k_End = k_Index < k_Cuts.size() ? std::min<size_t>(k_Cuts[k_Index].m_End, close) : close;
            const auto k_Segment = k_Blanks.Trimmed(k_Begin, k_End);
            k_Push(k_Segment.m_Start, k_Segment.m_End);
            if (!k_DocumentLevel)
            {
                const auto k_Inner = k_Blanks.Trimmed(open, close);
                k_Push(k_Inner.m_Start, k_Inner.m_End);
                const auto& frame = k_Scan.m_Frames[static_cast<size_t>(frameId)];
                k_Push(frame.m_Start, frame.m_End == TextScan::k_Unclosed ? text.size() : frame.m_End + 1);
            }
        };
        // Once only the whole-document level is left to add, more frames cannot add
        // a level: stop, so a deep unclosed stack costs positions x levels, not
        // positions x depth.
        for (auto frame = k_Scan.m_Innermost[k_Rank]; frame >= -1 && chain.size() + 1 < k_MaxSelectionLevels;)
        {
            k_Climb(frame);
            frame = frame < 0 ? -2 : k_Scan.m_Frames[static_cast<size_t>(frame)].m_Parent;
        }
        k_Push(0, text.size(), true);
        // Nested objects, outermost level first.
        Json parent;
        for (const auto& level : std::views::reverse(chain))
        {
            auto node = Json::Object().Set("range", k_Lines.Range(level, m_Utf8));
            if (!parent.IsNull())
            {
                node.Set("parent", std::move(parent));
            }
            parent = std::move(node);
        }
        result.Push(std::move(parent));
    }
    return result;
}
} // namespace Agni::Lsp
