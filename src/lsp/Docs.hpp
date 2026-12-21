#pragma once

// `///` documentation above a declaration, shared by completion, hover and
// signatureHelp. The block is found by a live line scan of the (possibly
// unsaved) text and formatted through src/doc/ (D310: body + tag sections, the
// same parse as `agni doc`).
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "doc/DocComment.hpp"
#include "lsp/Bounds.hpp"
#include "source/Span.hpp"

namespace Agni::Lsp
{
// Results are cut at max_completion_doc_bytes. Line starts and results are
// cached per request, so untrusted text costs O(size) however many items share
// a line.
class Docs
{
    struct Entry
    {
        Doc::DocComment m_Comment;
        std::string m_Markdown;
    };
    std::map<const std::string*, std::vector<size_t>> m_Starts;
    std::map<std::pair<const std::string*, size_t>, Entry> m_Found;
    auto LookupEntry(const std::string& text, Span declaration) -> const Entry&;

public:
    // Editor Markdown (doc::editor_markdown) of the block directly above
    // `declaration`'s line.
    auto operator()(const std::string& text, Span declaration) -> const std::string&
    {
        return LookupEntry(text, declaration).m_Markdown;
    }
    // The parsed block (body + tags), e.g. for a parameter's `@param` text.
    auto Comment(const std::string& text, Span declaration) -> const Doc::DocComment&
    {
        return LookupEntry(text, declaration).m_Comment;
    }
};
} // namespace Agni::Lsp
