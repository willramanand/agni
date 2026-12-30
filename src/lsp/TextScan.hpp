#pragma once

// A tolerant lexical scan of a document's text (history.md#editor-tooling-r3
// R3b.7, D236): bracket pairs, text literals, comments and `import` statements,
// found without a parser so folding, selection and signature help keep working
// on text that does not parse (mid-edit).
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "lsp/Bounds.hpp"
#include "source/Span.hpp"

namespace Agni::Lsp
{
struct ScanFrame
{
    char m_Open = '(';     // '(', '[' or '{'
    uint32_t m_Start = 0;  // offset of the opener
    uint32_t m_End = 0;    // offset of the closer; `TextScan::unclosed` when it never closed
    int32_t m_Parent = -1; // enclosing frame; -1 = document level
};
// A place where a frame's current segment ends: `;` and `,` (end = the offset,
// next = after it), or the `}` that closes a child block (end = next = after
// it).
struct ScanCut
{
    uint32_t m_End = 0, m_Next = 0;
    bool m_Comma = false;
};
struct ScanToken
{
    enum class Kind : char
    {
        String = 's',
        LineComment = 'l',
        BlockComment = 'b'
    } m_Kind = Kind::String;
    Span m_Span;          // a string includes its quotes; a line comment stops before the
                          // newline
    bool m_Closed = true; // false: unterminated string / block comment (runs to
                          // the line / text end)
};
struct TextScan
{
    static constexpr uint32_t k_Unclosed = UINT32_MAX;
    static constexpr int32_t k_Unseen = -2; // `innermost` for a probe past a truncated scan
    std::vector<ScanFrame> m_Frames;        // in opener order
    std::vector<ScanToken> m_Tokens;        // strings and comments in text order
    std::vector<Span> m_Imports;            // `import ... ;` at document level
    std::vector<int32_t> m_Innermost;       // per probe offset: innermost open frame, -1, or `unseen`
    bool m_Truncated = false;               // the work bound was hit; the rest of the text is unseen
    std::vector<uint32_t> m_CutBegin;       // CSR over `sorted_cuts`: frame f -> [f + 1, f + 2)
    std::vector<ScanCut> m_SortedCuts;
    [[nodiscard]]
    auto Cuts(int32_t frame) const -> std::span<const ScanCut>
    {
        const auto k_Slot = static_cast<size_t>(frame) + 1;
        const auto k_From = m_CutBegin[k_Slot];
        const auto k_To = m_CutBegin[k_Slot + 1];
        return {m_SortedCuts.data() + k_From, k_To - k_From};
    }
    // The string / comment token that holds a cursor placed at `offset` (typing
    // there would extend it), or null.
    [[nodiscard]]
    auto TokenAt(size_t offset) const -> const ScanToken*;
    // The end of the last code byte before `at`, stepping back over whitespace
    // and comments, never below `floor` (c-debt-batch1: ` from p` placement
    // before a body).
    [[nodiscard]]
    auto CodeEndBefore(const std::string& text, size_t at, size_t floor) const -> size_t;
};
// `probes` ascending. Scanning stops after max_scan_items frames, cuts and
// tokens (`truncated`).
auto ScanText(const std::string& text, const std::vector<size_t>& probes = {}) -> TextScan;
} // namespace Agni::Lsp
