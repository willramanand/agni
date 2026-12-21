#ifndef AGNI_SRC_LSP_DOCS_H_
#define AGNI_SRC_LSP_DOCS_H_

// `///` documentation above a declaration, shared by completion, hover and
// signatureHelp. The block is found by a live line scan of the (possibly
// unsaved) text and formatted through src/doc/ (D310: body + tag sections, the
// same parse as `agni doc`).
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "doc/DocComment.hpp"
#include "lsp/bounds.h"
#include "source/Span.hpp"

namespace Agni::lsp {
// Results are cut at max_completion_doc_bytes. Line starts and results are
// cached per request, so untrusted text costs O(size) however many items share
// a line.
class Docs {
  struct Entry {
    Doc::DocComment comment;
    std::string markdown;
  };
  std::map<const std::string*, std::vector<size_t>> starts_;
  std::map<std::pair<const std::string*, size_t>, Entry> found_;
  const Entry& LookupEntry(const std::string& text, Span declaration);

 public:
  // Editor Markdown (doc::editor_markdown) of the block directly above
  // `declaration`'s line.
  const std::string& operator()(const std::string& text, Span declaration) {
    return LookupEntry(text, declaration).markdown;
  }
  // The parsed block (body + tags), e.g. for a parameter's `@param` text.
  const Doc::DocComment& Comment(const std::string& text, Span declaration) {
    return LookupEntry(text, declaration).comment;
  }
};
}  // namespace Agni::lsp

#endif  // AGNI_SRC_LSP_DOCS_H_
