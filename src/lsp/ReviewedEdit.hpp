#pragma once

#include "diagnostic_render.hpp"

namespace Agni::Lsp
{
// Construct once per code-action request from the current document. Never
// accept the client's diagnostic message or its copy of an edit as evidence.
class ReviewedEdits
{
    std::string_view m_File, m_Text;
    std::optional<std::string> m_Hash;

    [[nodiscard]]
    auto Boundary(size_t at) const -> bool
    {
        return at <= m_Text.size() &&
               (at == m_Text.size() || ((static_cast<unsigned char>(m_Text[at]) & 0xc0U) != 0x80U &&
                                        (!at || m_Text[at - 1] != '\r' || m_Text[at] != '\n')));
    }

public:
    ReviewedEdits(std::string_view path, std::string_view snapshot) : m_File(path), m_Text(snapshot)
    {
    }

    auto Matches(const ReviewedFix& fix) -> bool
    {
        if (fix.m_File != m_File || fix.m_OriginalSha256.empty() || fix.m_Edits.empty())
        {
            return false;
        }
        // Producers supply ranges in source order. Never publish a partial
        // edit if the other parts conflict or lie outside this snapshot.
        std::optional<Span> previous;
        for (const auto& [k_Bytes, k_Replacement] : fix.m_Edits)
        {
            if (k_Bytes.m_End < k_Bytes.m_Start || !Boundary(k_Bytes.m_Start) || !Boundary(k_Bytes.m_End) ||
                (previous && (k_Bytes.m_Start < previous->m_End || k_Bytes.m_Start == previous->m_Start)))
            {
                return false;
            }
            previous = k_Bytes;
        }
        if (!m_Hash)
        {
            m_Hash = sha256_hex(m_Text);
        }
        return *m_Hash == fix.m_OriginalSha256;
    }
};
} // namespace Agni::Lsp
