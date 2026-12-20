#ifndef AGNI_SRC_LSP_REVIEWED_EDIT_H_
#define AGNI_SRC_LSP_REVIEWED_EDIT_H_

#include "diagnostic_render.hpp"

namespace Agni::lsp {
// Construct once per code-action request from the current document. Never
// accept the client's diagnostic message or its copy of an edit as evidence.
class ReviewedEdits {
  std::string_view file_, text_;
  std::optional<std::string> hash_;

  bool Boundary(size_t at) const {
    return at <= text_.size() &&
           (at == text_.size() ||
            ((static_cast<unsigned char>(text_[at]) & 0xc0U) != 0x80U &&
             !(at && text_[at - 1] == '\r' && text_[at] == '\n')));
  }

 public:
  ReviewedEdits(std::string_view path, std::string_view snapshot)
      : file_(path), text_(snapshot) {}

  bool Matches(const ReviewedFix& fix) {
    if (fix.m_File != file_ || fix.m_OriginalSha256.empty() || fix.m_Edits.empty()) {
      return false;
    }
    // Producers supply ranges in source order. Never publish a partial
    // edit if the other parts conflict or lie outside this snapshot.
    std::optional<Span> previous;
    for (const auto& [bytes, replacement] : fix.m_Edits) {
      if (bytes.m_End < bytes.m_Start || !Boundary(bytes.m_Start) ||
          !Boundary(bytes.m_End) ||
          (previous &&
           (bytes.m_Start < previous->m_End || bytes.m_Start == previous->m_Start))) {
        return false;
      }
      previous = bytes;
    }
    if (!hash_) {
      hash_ = sha256_hex(text_);
    }
    return *hash_ == fix.m_OriginalSha256;
  }
};
}  // namespace Agni::lsp

#endif  // AGNI_SRC_LSP_REVIEWED_EDIT_H_
